"""Opt-in directional listening ring in Home Assistant turns (PR #531 review).

Real esphomed against fake ledd/micd sockets: the 300 ms beam re-read, the
12 degree re-send threshold, the solid-ring fallback when confidence is lost
(low contrast, stale snapshot, micd stalled), at most one micd query in flight,
the default pulse when the option is off, and the same cue for device-wake and
server-wake turns. No host devices are touched."""
import json,os,pathlib,select,socket,struct,tempfile,threading,time,unittest
import test_esphomed as base
from test_esphomed import Daemon,frame,num,receive,text,SERVER_WAKE_CONFIG

class Mic:
 """Fake micd: answers "beams" with .snapshot after .delay seconds and records,
 per query, when it arrived and when esphomed's connection ended."""
 def __init__(self,path):
  self.path=path;self.snapshot={'running':True,'age_ms':8,'hops':1,'contrast_db':6.0,'selected_deg':90};self.delay=0.0
  self.times=[];self.spans=[];self.lock=threading.Lock();self.stop=False
  self.sock=socket.socket(socket.AF_UNIX);self.sock.bind(str(path));self.sock.listen(16);self.sock.settimeout(.05)
  self.thread=threading.Thread(target=self.run);self.thread.start()
 def run(self):
  while not self.stop:
   try:c,_=self.sock.accept()
   except (TimeoutError,socket.timeout):continue
   threading.Thread(target=self.handle,args=(c,),daemon=True).start()
 def handle(self,c):
  c.settimeout(2);b=bytearray();arrived=None
  try:
   while b'\n' not in b:
    z=c.recv(4096)
    if not z:return
    b+=z
   req=json.loads(b.split(b'\n')[0])
   arrived=time.monotonic()
   with self.lock:self.times.append(arrived)
   end=time.monotonic()+self.delay
   while time.monotonic()<end and not self.stop:
    # A stalled micd: hold the query until esphomed gives up and closes it.
    r,_,_=select.select([c],[],[],.01)
    if r and not c.recv(1):return
   c.sendall((json.dumps({'v':1,'id':req['id'],'ok':True,'data':dict(self.snapshot)})+'\n').encode())
  except (OSError,ValueError):pass
  finally:
   if arrived is not None:
    with self.lock:self.spans.append((arrived,time.monotonic()))
   c.close()
 def queries(self):
  with self.lock:return list(self.times)
 def close(self):self.stop=True;self.thread.join(2);self.sock.close()

class DirectionDaemon(Daemon):
 direction=True
 def setUp(self):
  self.mtmp=tempfile.TemporaryDirectory(prefix='esphomed-mic-',dir=os.environ.get('TMPDIR'));self.mic=Mic(pathlib.Path(self.mtmp.name)/'mic.sock')
  self.extra_args=['--mic-socket',str(self.mic.path)];direction=self.direction
  class LedStatus(base.Adapter):
   # ledd's status carries the opt-in setting from the first poll on.
   def __init__(self,path,kind):
    if kind=='led':self.status={'brightness':50,'listening_direction':direction}
    super().__init__(path,kind)
  saved=base.Adapter;base.Adapter=LedStatus
  try:super().setUp()
  finally:base.Adapter=saved
 def tearDown(self):
  try:super().tearDown()
  finally:self.mic.close();self.mtmp.cleanup()
 def led_patterns(self):return [r['args'] for r in self.adapters['led'].calls if r['cmd']=='pattern' and (r.get('args') or {}).get('owner')=='esphome']
 def directions(self):return [a for a in self.led_patterns() if a.get('name')=='direction']
 def wait_for(self,predicate,what,timeout=2.5):
  end=time.monotonic()+timeout
  while time.monotonic()<end:
   if predicate():return
   time.sleep(.01)
  self.fail('timed out waiting for '+what+'; led='+repr(self.led_patterns())+' mic='+repr(len(self.mic.queries())))
 def wake_turn(self):
  self.wait_for(lambda:any(r['cmd']=='status' for r in self.adapters['led'].calls),'the first ledd status poll')
  time.sleep(.05);self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));wake=self.adapters['wake'];wake.wait_streams();wake.samples(0);time.sleep(.15);wake.wake(100)
  self.assertEqual(receive(self.s)[0],90)

class Tracking(DirectionDaemon):
 def test_tracks_every_300ms_and_resends_only_on_12_degree_moves(self):
  self.wake_turn()
  self.wait_for(lambda:any(a.get('azimuth')==90 for a in self.directions()),'the first pointer')
  first=self.directions()[0];self.assertEqual((first['profile'],first['repeats'],first['azimuth']),('listening',0,90))
  self.assertFalse(any(a.get('name')=='pulse' for a in self.led_patterns()),'with the option on the turn starts with the direction cue, not the pulse')
  # A move below the threshold is polled but not re-sent.
  self.mic.snapshot['selected_deg']=101;sent=len(self.directions());time.sleep(1.0)
  self.assertEqual(len(self.directions()),sent,'an 11 degree move must not re-send the cue')
  q=self.mic.queries();gaps=[b-a for a,b in zip(q,q[1:])]
  self.assertGreaterEqual(len(q),4,'the snapshot is re-read while listening')
  self.assertTrue(all(g>=.27 for g in gaps),('re-read no faster than every 300 ms',gaps))
  self.assertTrue(all(g<=.6 for g in gaps[1:]),('re-read about every 300 ms',gaps))
  # 12 degrees from the shown pointer (90) is a move; wrap-around is measured the short way.
  self.mic.snapshot['selected_deg']=102
  self.wait_for(lambda:self.directions()[-1].get('azimuth')==102,'the 12 degree re-send')
  self.mic.snapshot['selected_deg']=355
  self.wait_for(lambda:self.directions()[-1].get('azimuth')==355,'a large move')
  self.mic.snapshot['selected_deg']=5;sent=len(self.directions());time.sleep(.8)
  self.assertEqual(len(self.directions()),sent,'355 -> 5 is 10 degrees across north, not 350')
  self.mic.snapshot['selected_deg']=7
  self.wait_for(lambda:self.directions()[-1].get('azimuth')==7,'12 degrees across north')

class Fallback(DirectionDaemon):
 def test_lost_confidence_falls_back_to_the_solid_ring(self):
  self.wake_turn()
  self.wait_for(lambda:any(a.get('azimuth')==90 for a in self.directions()),'the first pointer')
  solid=lambda:'azimuth' not in self.directions()[-1]
  for change in ({'contrast_db':1.5},{'age_ms':900},{'running':False}):
   self.mic.snapshot.update(change)
   self.wait_for(solid,'the solid ring after '+repr(change))
   sent=len(self.directions());time.sleep(.7)
   self.assertEqual(len(self.directions()),sent,'the solid ring is sent once, not on every poll')
   self.mic.snapshot.update({'running':True,'age_ms':8,'contrast_db':6.0,'selected_deg':200})
   self.wait_for(lambda:self.directions()[-1].get('azimuth')==200,'the pointer once confident again')
   self.mic.snapshot['selected_deg']=90
   self.wait_for(lambda:self.directions()[-1].get('azimuth')==90,'the pointer back at 90')

class Stall(DirectionDaemon):
 def test_one_query_in_flight_and_solid_ring_while_micd_stalls(self):
  self.wake_turn()
  self.wait_for(lambda:any(a.get('azimuth')==90 for a in self.directions()),'the first pointer')
  start=len(self.mic.queries());self.mic.delay=5.0;time.sleep(2.0)
  stalled=self.mic.queries()[start:]
  with self.mic.lock:spans=sorted(s for s in self.mic.spans if s[0]>=stalled[0])
  # A held query ends when esphomed gives up (500 ms) and closes it; the next
  # may only start after that. 50 ms covers this fixture's close detection.
  overlaps=[a[1]-b[0] for a,b in zip(spans,spans[1:]) if a[1]-b[0]>.05]
  self.assertEqual(overlaps,[],'never more than one micd query open at a time')
  self.assertTrue(all(.4<=e-a<=.8 for a,e in spans),('a stalled query is abandoned at its deadline',spans))
  self.assertGreaterEqual(len(stalled),2,'a timed-out query is retried')
  self.assertLessEqual(len(stalled),5,'a stalled micd is not queried every 300 ms on top of open queries')
  self.assertNotIn('azimuth',self.directions()[-1],'a stalled micd is no confidence: the stale pointer is dropped')
  # Other daemon work keeps its job slots: an HA media command still reaches radiod.
  self.s.sendall(frame(65,b'\x0d'+struct.pack('<I',1)+num(6,1)+text(7,'http://example.invalid/radio.mp3')))
  self.wait_for(lambda:any(r['cmd']=='play' for r in self.adapters['radio'].calls),'the radio job while micd stalls')
  self.mic.delay=0.0

class Disabled(DirectionDaemon):
 direction=False
 def test_default_keeps_the_pulse_and_never_asks_micd(self):
  self.wake_turn()
  self.wait_for(lambda:any(a.get('name')=='pulse' for a in self.led_patterns()),'the listening pulse')
  pulse=[a for a in self.led_patterns() if a.get('name')=='pulse'][0]
  self.assertEqual((pulse['profile'],pulse['profile_colour']),('listening',True))
  time.sleep(.8)
  self.assertEqual(self.directions(),[],'no direction cue while the option is off')
  self.assertEqual(self.mic.queries(),[],'micd is not asked while the option is off')

class ServerWake(DirectionDaemon):
 config_fields=SERVER_WAKE_CONFIG
 def test_server_wake_turn_uses_the_same_direction_cue(self):
  self.wait_for(lambda:any(r['cmd']=='status' for r in self.adapters['led'].calls),'the first ledd status poll')
  time.sleep(.05);self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  t,b=receive(self.s);self.assertEqual(t,90);self.assertIn(num(3,3),b)
  self.wait_for(lambda:any(x.get('azimuth')==90 for x in self.directions()),'the server-wake pointer')
  self.assertFalse(any(x.get('name')=='pulse' for x in self.led_patterns()),'a server-wake turn must not start with the pulse')

class ServerWakeDisabled(DirectionDaemon):
 config_fields=SERVER_WAKE_CONFIG;direction=False
 def test_server_wake_turn_keeps_the_default_pulse(self):
  self.wait_for(lambda:any(r['cmd']=='status' for r in self.adapters['led'].calls),'the first ledd status poll')
  time.sleep(.05);self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  t,b=receive(self.s);self.assertEqual(t,90)
  self.wait_for(lambda:any(x.get('name')=='pulse' for x in self.led_patterns()),'the server-wake pulse')
  self.assertEqual(self.directions(),[]);self.assertEqual(self.mic.queries(),[])

if __name__=='__main__':unittest.main()
