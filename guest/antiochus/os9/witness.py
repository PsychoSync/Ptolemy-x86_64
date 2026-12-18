#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read unscaled RGB from the acknowledged Tiger display, keeping the guest verdict."""
from pathlib import Path
import re
import struct
import sys
import zlib
from compare import fields, metrics, read
from inspection import pixel_error, corrupt


def crop(path,x,y,w,h):
    data = path.read_bytes()
    if not data.startswith(b'\x89PNG\r\n\x1a\n'):
        raise ValueError('PNG required')
    pos,stream,ended = 8,bytearray(),False
    width = height = step = 0
    while pos+12<=len(data):
        n,tag = struct.unpack_from('>I4s',data,pos)
        chunk = data[pos+8:pos+8+n]
        if pos+12+n>len(data) or zlib.crc32(tag+chunk)!=struct.unpack_from('>I',data,pos+8+n)[0]:
            raise ValueError('invalid PNG chunk')
        if tag==b'IHDR':
            width,height,depth,color,comp,filt,inter = struct.unpack('>IIBBBBB',chunk)
            if depth!=8 or color not in (2,6) or comp or filt or inter or width*height>8388608:
                raise ValueError('need RGB(A)8 non-interlaced capture')
            step = 3 if color==2 else 4
        if tag==b'IDAT':
            stream.extend(chunk)
        if tag==b'IEND':
            ended = True
            break
        pos += n+12
    if not ended or x<0 or y<0 or x+w>width or y+h>height:
        raise ValueError('unusable screen coordinates')
    stride = step*width
    length = (1+stride)*height
    z = zlib.decompressobj()
    raw = z.decompress(bytes(stream),length+1)
    if not z.eof or len(raw)!=length:
        raise ValueError('unusable PNG payload')
    out,prev = bytearray(),bytearray(stride)
    for j in range(y+h):
        offset = j*(stride+1)
        kind = raw[offset]
        row = bytearray(raw[offset+1:offset+1+stride])
        if kind>4:
            raise ValueError('invalid PNG filter')
        if kind:
            for i in range((x+w)*step):
                a,b,c = row[i-step] if i>=step else 0,prev[i],prev[i-step] if i>=step else 0
                if kind==4:
                    da,db,dc = abs(b-c),abs(a-c),abs(a+b-2*c)
                    pred = a if da<=db and da<=dc else b if db<=dc else c
                else:
                    pred = (0,a,b,(a+b)//2)[kind]
                row[i] = (row[i]+pred)&255
        if j>=y:
            if step==4 and any(alpha!=255 for alpha in row[x*step+3:(x+w)*step:4]):
                raise ValueError('nonopaque screen pixels')
            for i in range(x*step,(x+w)*step,step):
                out.extend(row[i:i+3])
        prev = row
    return bytes(out)


def verify(path):
    read(path)
    log = (path/'result.txt').read_bytes().decode('mac_roman').splitlines()
    if not log or ' classic=1 ' not in log[0] or not log[-1].startswith('# end '):
        raise ValueError('require completed Classic capture run')
    seen = set()
    result = 0
    for line in log:
        m = re.fullmatch(r'# hold ((\d{4})-([01])) x=(-?\d+) y=(-?\d+)',line)
        if not m:
            continue
        tag,n,scene,x,y = m.groups()
        scene = int(scene)
        if log.count('# ack '+tag)!=1 or tag in seen:
            raise ValueError('missing or duplicate acknowledgement '+tag)
        seen.add(tag)
        w,h = (640,400) if scene else (128,128)
        png = crop(path/(tag+'.png'),int(x),int(y),w,h)
        ref = (path/((tag if scene else n)+'-k.ppm')).read_bytes()
        hdr = f'P6\n{w} {h}\n255\n'.encode()
        if not ref.startswith(hdr) or len(ref)!=len(hdr)+w*h*3:
            raise ValueError('invalid KAT')
        ref = ref[len(hdr):]
        rows = [l for l in log if not l.startswith('#') and fields(l.split()).get('n')==str(int(n))]
        if len(rows)!=1:
            raise ValueError('no unique case for '+tag)
        if scene:
            info = pixel_error(png,ref)
            failed = corrupt(info)
        else:
            tol = int(fields(rows[0].split())['tol'])
            if tol not in (4,9):
                raise ValueError('unexpected RAVE tolerance')
            info = metrics(png,ref,tol)
            failed = info[0]!=0
        print(tag,rows[0].split()[0], 'guest',rows[0].split()[1], 'display','FAIL' if failed else 'pass',info)
        result |= int(failed)
    if not seen or len(seen)!=sum(l.startswith('# begin ') for l in log):
        raise ValueError('incomplete witness coverage')
    return result


if __name__=='__main__':
    try:
        raise SystemExit(verify(Path(sys.argv[1])))
    except (IndexError,OSError,ValueError,KeyError,struct.error,zlib.error) as e:
        print(e)
        raise SystemExit(2)
