#!/usr/bin/env python3
"""Merge a target's extra OpenAPI paths and tags into the staged openapi.json.

Usage: merge-openapi-paths.py STAGED_OPENAPI FRAGMENT

A target documents only the routes it adds, instead of carrying a full copy of
the shared document that falls behind it.  A path or tag the shared document
already has is an error, so a target cannot silently redefine a shared route.
"""
import json
import sys


def main(staged, fragment):
    with open(staged, encoding="utf-8") as handle:
        document = json.load(handle)
    with open(fragment, encoding="utf-8") as handle:
        extra = json.load(handle)
    paths = document.setdefault("paths", {})
    for path, item in extra.get("paths", {}).items():
        if path in paths:
            raise SystemExit(f"{fragment}: {path} is already in the shared document")
        paths[path] = item
    tags = document.setdefault("tags", [])
    known = {tag.get("name") for tag in tags}
    for tag in extra.get("tags", []):
        if tag.get("name") in known:
            raise SystemExit(f"{fragment}: tag {tag.get('name')} is already defined")
        tags.append(tag)
    with open(staged, "w", encoding="utf-8") as handle:
        json.dump(document, handle, indent=2, ensure_ascii=False)
        handle.write("\n")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    main(sys.argv[1], sys.argv[2])
