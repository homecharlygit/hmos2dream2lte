#!/usr/bin/env python3
"""BCM4774 RAM patch for lhd: Samsung's kernel ships it as C string literals (drivers/sensorhub/brcm/bbdpl/
bbd_patch_file_dream_p.h); write it as the text file bcm4774.ko serves on /dev/bbd_patch (request_firmware
"bcm4774_patch.txt", install it in /vendor/firmware).

usage: bcm4774_patch.py <bbd_patch_file_dream_p.h> <out.txt>"""
import ast
import re
import sys

src = open(sys.argv[1], encoding="latin-1").read()
parts = re.findall(r'"((?:[^"\\]|\\.)*)"', src)
data = "".join(ast.literal_eval('"' + p + '"') for p in parts).encode("latin-1")
# the C array also holds the string's terminating NUL
open(sys.argv[2], "wb").write(data + b"\0")
print("%d bytes" % (len(data) + 1))
