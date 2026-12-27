#!/usr/bin/env python3
"""Generate the pages scripts/winweb.txt opens: INDEX.HTM (text styles, a
floating picture, lists, tables, a form), PAGE2.HTM, a redirection to it
and pictures (PNG, one of them interlaced and partly transparent, GIF).

    mkweb.py DIRECTORY
"""
import gzip
import os
import struct
import sys
import zlib

if len(sys.argv) != 2:
    raise SystemExit('usage: mkweb.py DIRECTORY')
to = sys.argv[1]
os.makedirs(to, exist_ok=True)


def write(name, data):
    with open(os.path.join(to, name), 'wb') as f:
        f.write(data.encode('utf-8') if isinstance(data, str) else data)


def png(name, w, h, pixel, interlaced):
    """pixel(x, y): red, green, blue and how opaque"""
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    passes = [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2),
              (0, 1, 1, 2)] if interlaced else [(0, 0, 1, 1)]
    raw = b''
    for x0, y0, dx, dy in passes:
        for y in range(y0, h, dy):
            if x0 < w:
                raw += b'\0' + b''.join(bytes(pixel(x, y)) for x in range(x0, w, dx))
    head = struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, int(interlaced))
    write(name, b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', head) + chunk(b'IDAT', zlib.compress(raw, 9)) +
          chunk(b'IEND', b''))


def sky(x, y):
    if (x - 60) ** 2 + (y - 40) ** 2 < 30 ** 2:
        return 255, 220, 20, 255
    return x * 2, y * 3, 255 - x, 255


def ring(x, y):
    far = (x - 24) ** 2 + (y - 24) ** 2
    return 200, 20, 20, 255 if 14 ** 2 < far < 22 ** 2 else 0


png('SKY.PNG', 120, 80, sky, False)
png('RING.PNG', 48, 48, ring, True)
# 8 x 8, two colours: each pixel's code is sent plain, with a clear code (4)
# before every two of them, so that no code gets longer than 3 bits
bits, n = 0, 0
for y in range(8):
    for x in range(0, 8, 2):
        for code in (4, int(x > y), int(x + 1 > y)):
            bits |= code << n
            n += 3
bits |= 5 << n
data = bits.to_bytes((n + 10) // 8, 'little')
write('MARK.GIF', b'GIF89a' + struct.pack('<HHBBB', 8, 8, 0x80, 0, 0) + b'\x00\x00\xc0\xff\xff\xff' +
      b',' + struct.pack('<HHHHB', 0, 0, 8, 8, 0) + b'\x02' + bytes([len(data)]) + data + b'\0;')

index = """<!DOCTYPE html>
<html><head><title>Мурмулятор: a test page</title><meta charset="utf-8"></head>
<body bgcolor="#fffaf0">
<h1>Мурмулятор</h1>
<p>Plain, <b>bold</b>, <i>italic</i>, <u>underlined</u>, <s>struck</s>, <tt>fixed</tt>, x<sup>2</sup>,
H<sub>2</sub>O, <font color=red size=+2>large red</font>. Съешь ещё этих мягких французских булок.
<p><a href="page2.htm">The second page</a>, <a href="moved">moved</a>, <a href="packed.htm">compressed</a>,
<a href="none.htm">none</a>, <a href="http://dead/">no server</a>, <a href="#end">the end</a>
<p><img src="sky.png" align=left hspace=6 alt="sky">A picture with the text beside it. Lorem ipsum dolor sit
amet, consectetur adipiscing elit, sed do eiusmod tempor incididunt ut labore et dolore magna aliqua.
<br clear=all>
<ul><li>First<li>Second<ul><li>Nested</ul></ul><ol start=9><li>Nine<li>Ten</ol>
<table border=1 cellpadding=3><caption>A table</caption>
<tr><th>Name<th>Value<th rowspan=2>Tall<tr><td>one<td align=right>1
<tr bgcolor="#ccccff"><td colspan=2>two columns<td><img src="ring.png" width=24 height=24></table>
<table width="80%" cellspacing=0 cellpadding=4><tr><td width=100 bgcolor=navy valign=top>
<font color=white>Menu<br>Item</font><td bgcolor="#dddddd"><img src="ring.png"> <img src="mark.gif" width=32
height=32> <img src="none.gif" alt="missing"></table>
<form action="http://echo/form" method=post><p>Name: <input name=name value="Иван">
<input type=checkbox name=c checked> check <input type=radio name=r value=1 checked> one
<input type=radio name=r value=2> two <select name=s><option>Alpha<option selected>Beta</select>
<textarea name=t cols=20 rows=2>Some text</textarea> <input type=submit value="Send"></form>
<pre>preformatted	tab
  indented</pre>
<h2><a name=end>The end</a></h2>
</body></html>
"""
write('INDEX.HTM', index)
write('PACKED.HTM.GZ', gzip.compress(index.encode('utf-8'), mtime=0))
write('MOVED.TO', 'page2.htm')
write('PAGE2.HTM', '<title>Page 2</title><h1>Page 2</h1><p><a href="index.htm">Back to the first</a>')
print(to + ':', len(os.listdir(to)), 'files')
