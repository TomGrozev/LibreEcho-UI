"""startup-ready follows the configured topology, not which daemons are alive.

The init script is run for real with overridable runtime directories.  Each
case starts the daemon, publishes the pidfiles and sockets the selected
topology owns, and checks whether the readiness marker appears.
"""
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
INIT = ROOT / "init/libreecho-web.init"

BASE_SERVICES = ("networkd", "timed", "audiod", "micd", "ledd", "web")
BASE_SOCKETS = ("network", "audio", "mic", "led")
VOICE_SERVICES = ("sttd", "ttsd", "agentd")
VOICE_SOCKETS = ("stt", "tts", "agent")

FAKE_DAEMON = """#!/bin/sh
trap 'exit 0' TERM INT
while :; do sleep 1; done
"""
FAKE_ESPHOMED = """#!/bin/sh
exit "$FAKE_ESPHOMED_STATUS"
"""
PAYLOADS = ("stt", "tts", "assistant")


def mount_line(index, mount_point, options="ro,nosuid,nodev", fstype="squashfs"):
    return (f"{30 + index} 20 7:{index} / {mount_point} {options} - "
            f"{fstype} /dev/loop{index} ro\n")


class StartupReadinessTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.var_run = self.root / "var/run"
        self.socket_dir = self.root / "run"
        self.var_run.mkdir(parents=True)
        self.socket_dir.mkdir(parents=True)
        self.marker = self.root / "startup-ready"
        self.pidfile = self.var_run / "libreecho-web.pid"
        self.config = self.root / "web-config.json"
        self.policy = self.root / "feature-policy"
        self.policy.write_text("redistributable\n")
        # A production image whose feature transaction succeeded and mounted
        # every local-assistant payload: the reconciler starts sttd, ttsd and
        # agentd.  Cases that change the topology rewrite these.
        self.profile = self.root / "service-profile"
        self.profile.write_text("production\n")
        self.features_status = self.root / "features-status"
        self.features_status.write_text("features_state=ready\nfeatures_error=\n")
        self.feature_root = self.root / "features"
        self.mountinfo = self.root / "mountinfo"
        self.mount_payloads(PAYLOADS)
        self.daemon = self.root / "fake-web"
        self.daemon.write_text(FAKE_DAEMON)
        self.daemon.chmod(0o755)
        self.esphomed = self.root / "fake-esphomed"
        self.esphomed.write_text(FAKE_ESPHOMED)
        self.esphomed.chmod(0o755)
        self.holders = []
        self.process = None

    def tearDown(self) -> None:
        if self.process is not None:
            try:
                os.killpg(self.process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            self.process.wait()
        for holder in self.holders:
            holder.close()
        if self.pidfile.exists():
            try:
                pid = int(self.pidfile.read_text().split()[0])
                if pid != os.getpid():
                    os.kill(pid, signal.SIGKILL)
            except (ProcessLookupError, ValueError, IndexError):
                pass
        self.temporary.cleanup()

    def mount_payloads(self, payloads) -> None:
        self.mountinfo.write_text("".join(
            mount_line(index, self.feature_root / name / "root")
            for index, name in enumerate(payloads)))

    def publish(self, services, sockets) -> None:
        for name in (*BASE_SERVICES, *services):
            (self.var_run / f"libreecho-{name}.pid").write_text(
                f"{os.getpid()}\n")
        for name in (*BASE_SOCKETS, *sockets):
            holder = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            holder.bind(str(self.socket_dir / f"{name}.sock"))
            self.holders.append(holder)

    def start(self, integrations, esphomed_status=0, mode=None) -> None:
        # None writes a config without the key; a string is written verbatim.
        if integrations is None:
            self.config.write_text(json.dumps({"hostname": "fixture"}))
        elif isinstance(integrations, str):
            self.config.write_text(integrations)
        else:
            document = {"integrations": integrations}
            if mode is not None:
                document["voice_pipeline_mode"] = mode
            self.config.write_text(json.dumps(document))
        environment = {
            **os.environ,
            "VAR_RUN": str(self.var_run),
            "SOCKET_DIR": str(self.socket_dir),
            "STARTUP_READY": str(self.marker),
            "PIDFILE": str(self.pidfile),
            "LOGFILE": str(self.root / "log"),
            "CONFIG_FILE": str(self.config),
            "DEFAULT_CONFIG_FILE": str(self.root / "missing-default"),
            "BT_READY_PATH": str(self.root / "bluetooth-ready"),
            "FEATURE_POLICY_FILE": str(self.policy),
            "SERVICE_PROFILE_FILE": str(self.profile),
            "FEATURES_STATUS_FILE": str(self.features_status),
            "FEATURE_ROOT": str(self.feature_root),
            "MOUNTINFO_FILE": str(self.mountinfo),
            "DAEMON": str(self.daemon),
            "LIBREECHO_ESPHOMED_DAEMON": str(self.esphomed),
            "LIBREECHO_ESPHOMED_PIDFILE": str(self.root / "esphomed.pid"),
            "LIBREECHO_ESPHOME_STATUS_FILE": str(self.root / "esphome-status.json"),
            "FAKE_ESPHOMED_STATUS": str(esphomed_status),
        }
        self.process = subprocess.Popen(
            ["/bin/sh", str(INIT), "start"],
            env=environment,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )

    def wait_for_marker(self, expected, label) -> None:
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            if self.marker.exists():
                break
            time.sleep(0.05)
        self.assertEqual(self.marker.exists(), expected, label)

    def test_local_topology_waits_for_the_whole_assistant(self) -> None:
        self.publish(VOICE_SERVICES, VOICE_SOCKETS)
        self.start(integrations=0)
        self.wait_for_marker(True, "local assistant ready")

    def test_local_topology_holds_until_agentd_is_up(self) -> None:
        # The reconciler starts sttd and agentd after web, so ttsd alone is the
        # normal intermediate state and must not publish the marker early.
        self.publish(("sttd", "ttsd"), ("stt", "tts"))
        self.start(integrations=0)
        self.wait_for_marker(False, "local assistant incomplete")

    def test_home_assistant_topology_ignores_voice_daemons(self) -> None:
        # No voice pidfiles at all: the HA topology runs only esphomed.
        self.publish((), ())
        self.start(integrations=1)
        self.wait_for_marker(True, "home assistant ready")

    def test_home_assistant_topology_waits_for_esphomed(self) -> None:
        self.publish((), ())
        self.start(integrations=1, esphomed_status=1)
        self.wait_for_marker(False, "home assistant esphomed unhealthy")

    def test_home_assistant_topology_does_not_accept_voice_liveness(self) -> None:
        # Voice daemons being alive is not what HA mode needs: a failing
        # esphomed must keep the gate closed.
        self.publish(VOICE_SERVICES, VOICE_SOCKETS)
        self.start(integrations=1, esphomed_status=1)
        self.wait_for_marker(False, "home assistant with stale voice stack")

    def test_missing_integrations_still_requires_airplay(self) -> None:
        # The historical default: no integrations mask counts AirPlay as
        # enabled, so airplayd must be up, and Home Assistant as disabled, so
        # the local assistant is the graph to wait for.
        self.publish(VOICE_SERVICES, VOICE_SOCKETS)
        self.start(integrations=None)
        self.wait_for_marker(False, "missing mask without airplayd")

    def test_missing_integrations_ready_with_airplay(self) -> None:
        self.publish((*VOICE_SERVICES, "airplayd"), (*VOICE_SOCKETS, "airplay"))
        self.start(integrations=None)
        self.wait_for_marker(True, "missing mask with airplayd")

    def test_malformed_integrations_still_requires_airplay(self) -> None:
        self.publish(VOICE_SERVICES, VOICE_SOCKETS)
        # Bluetooth reads this empty value as disabled, so only the AirPlay
        # default decides the outcome.
        self.start(integrations='{"integrations":}')
        self.wait_for_marker(False, "malformed mask without airplayd")

    def test_airplay_bit_requires_airplay(self) -> None:
        self.publish(VOICE_SERVICES, VOICE_SOCKETS)
        self.start(integrations=16)
        self.wait_for_marker(False, "airplay bit without airplayd")

    def test_gate_opens_promptly_after_the_last_service(self) -> None:
        # The probe must stay fast through boot: the marker follows the last
        # service within a fraction of a second, not a multi-second backoff.
        self.publish(("sttd", "ttsd"), ("stt", "tts"))
        self.start(integrations=0)
        time.sleep(4)
        self.assertFalse(self.marker.exists(), "gate opened early")
        self.publish_more(("agentd",), ("agent",))
        published = time.monotonic()
        deadline = published + 3
        while time.monotonic() < deadline and not self.marker.exists():
            time.sleep(0.02)
        self.assertTrue(self.marker.exists(), "gate never opened")
        self.assertLess(time.monotonic() - published, 1.0,
                        "gate opened too long after the last service")

    # The gate derives the voice services from the active topology and never
    # waits for one that nothing starts; otherwise the animation never ends.

    def test_local_topology_skips_a_payload_that_is_not_mounted(self) -> None:
        # No assistant payload: the reconciler cannot start agentd.
        self.mount_payloads(("stt", "tts"))
        self.publish(("sttd", "ttsd"), ("stt", "tts"))
        self.start(integrations=0)
        self.wait_for_marker(True, "local assistant without its payload")

    def test_local_topology_still_waits_for_a_mounted_payload(self) -> None:
        self.mount_payloads(("stt", "tts", "assistant"))
        self.publish(("sttd", "ttsd"), ("stt", "tts"))
        self.start(integrations=0)
        self.wait_for_marker(False, "agentd payload mounted but agentd down")

    def test_writable_payload_mount_is_not_started(self) -> None:
        # The reconciler refuses a payload root that is not a read-only
        # squashfs, so agentd never starts from it.
        self.mountinfo.write_text(
            mount_line(0, self.feature_root / "stt" / "root")
            + mount_line(1, self.feature_root / "tts" / "root")
            + mount_line(2, self.feature_root / "assistant" / "root",
                         options="rw,nosuid,nodev"))
        self.publish(("sttd", "ttsd"), ("stt", "tts"))
        self.start(integrations=0)
        self.wait_for_marker(True, "writable assistant payload")

    def test_custom_topology_waits_for_its_boot_contained_clients(self) -> None:
        # Custom (Wyoming) STT and TTS need no payload; with no payloads at
        # all, they are still started and still awaited, agentd is not.
        self.mount_payloads(())
        self.publish(("sttd",), ("stt",))
        self.start(integrations=0, mode="custom")
        self.wait_for_marker(False, "custom topology without ttsd")

    def test_custom_topology_without_assistant_payload_opens(self) -> None:
        self.mount_payloads(())
        self.publish(("sttd", "ttsd"), ("stt", "tts"))
        self.start(integrations=0, mode="custom")
        self.wait_for_marker(True, "custom topology clients up")

    def test_degraded_feature_transaction_starts_no_assistant(self) -> None:
        # libreecho-init skips the reconciler after a failed transaction.
        self.features_status.write_text(
            "features_state=degraded\nfeatures_error=target_activation_failed\n")
        self.publish((), ())
        self.start(integrations=0)
        self.wait_for_marker(True, "degraded features")

    def test_excluded_policy_starts_no_voice_services(self) -> None:
        self.policy.write_text("exclude\n")
        self.publish((), ())
        self.start(integrations=0)
        self.wait_for_marker(True, "excluded features")

    def test_diagnostic_profile_starts_no_voice_services(self) -> None:
        self.profile.write_text("diagnostic\n")
        self.publish((), ())
        self.start(integrations=1, esphomed_status=1)
        self.wait_for_marker(True, "diagnostic profile")

    def publish_more(self, services, sockets) -> None:
        for name in services:
            (self.var_run / f"libreecho-{name}.pid").write_text(
                f"{os.getpid()}\n")
        for name in sockets:
            holder = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            holder.bind(str(self.socket_dir / f"{name}.sock"))
            self.holders.append(holder)


if __name__ == "__main__":
    unittest.main()
