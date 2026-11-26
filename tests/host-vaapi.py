#!/usr/bin/env python3
"""Exercise a real host encoder; save and decode the returned Annex B streams.

Example: python3 tests/host-vaapi.py --endpoint 127.0.0.1:17997 \
  --token-file /path/to/token --output-dir /tmp/vaapi-test
Requires a running host service, a GPU, and ffmpeg/ffprobe on the test client.
"""
import argparse
import ctypes as C
import json
import mmap
from pathlib import Path
import re
import socket
import struct
import subprocess
import time


def read(sock, size):
    out=bytearray()
    while len(out)<size:
        chunk=sock.recv(size-len(out))
        if not chunk:raise EOFError('host closed the connection')
        out.extend(chunk)
    return bytes(out)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--endpoint',default='127.0.0.1:17997')
    parser.add_argument('--token-file',required=True,type=Path)
    parser.add_argument('--output-dir',required=True,type=Path)
    parser.add_argument('--shared-file',type=Path,help='same shared file mapped by the host service (local test only)')
    args=parser.parse_args()
    address,port=args.endpoint.rsplit(':',1);address=(address,int(port))
    token=args.token_file.read_bytes()
    if len(token)!=32:parser.error('token must contain exactly 32 bytes')
    args.output_dir.mkdir(parents=True,exist_ok=True)
    results=[]
    lz4=C.CDLL('liblz4.so.1')
    lz4.LZ4_compress_default.argtypes=[C.c_void_p,C.c_void_p,C.c_int,C.c_int]
    shared_memory=None
    if args.shared_file:
        with args.shared_file.open('r+b') as f:shared_memory=mmap.mmap(f.fileno(),0)

    # Rejected before hardware allocation.
    with socket.create_connection(address,timeout=5) as sock:
        bad=bytes([token[0]^1])+token[1:]
        sock.sendall(b'OKVAAPI1'+bad+struct.pack('!9I',640,480,30,15,22,0,1,12,48))
        assert sock.recv(1)==b'','invalid token accepted'
    with socket.create_connection(address,timeout=5) as sock:
        sock.sendall(b'OKVAAPI1'+token+struct.pack('!9I',4098,480,30,15,22,0,1,12,48))
        size,flags,pts=struct.unpack('!IIQ',read(sock,16))
        assert flags==0x80000000 and size<256,'oversized geometry accepted'
        read(sock,size)
    with socket.create_connection(address,timeout=5) as sock:
        sock.sendall(b'OKVAAPI1'+token+struct.pack('!9I',640,480,30,15,22,0,1,12,48))
        assert read(sock,16)==bytes(16)
        sock.sendall(struct.pack('!IIQ',1,2,0)+b'\x00')
        size,flags,pts=struct.unpack('!IIQ',read(sock,16))
        assert flags==0x80000000 and size<256,'invalid LZ4 block accepted'
        read(sock,size)

    # Distinct sessions exercise I420/NV12, two geometries, quality and VBR.
    cases=[(*case,shared) for shared in ([False,True] if shared_memory is not None else [False])
           for case in [(640,480,1,20,0),(640,480,2,40,0),(1280,720,1,29,0),(1280,720,2,22,3000)]]
    for width,height,pixel,qp,bitrate,shared in cases:
        name=f'{width}x{height}-fmt{pixel}-qp{qp}-rate{bitrate}-'+('shared' if shared else 'tcp')
        path=args.output_dir/(name+'.h264')
        sizes=[];keys=[]
        with socket.create_connection(address,timeout=5) as sock,path.open('wb') as output:
            sock.sendall(b'OKVAAPI1'+token+struct.pack('!9I',width,height,30,30,qp,bitrate,pixel|(0x80000000 if shared else 0),12,48))
            assert read(sock,16)==bytes(16),'invalid initialization ACK'
            for index in range(12):
                row=bytes(32+(x+index*11)%192 for x in range(width))
                y=row*height
                u=bytes([90])*(width*height//4);v=bytes([180])*(width*height//4)
                payload=y+(u+v if pixel==1 else bytes([90,180])*(width*height//4))
                pts=1000000000+index*33333333
                flags=1 if index in (0,5) else 0
                if shared:
                    shared_memory[:len(payload)]=payload;flags|=4
                elif index%2:
                    packed=C.create_string_buffer(len(payload))
                    size=lz4.LZ4_compress_default(payload,packed,len(payload),len(payload))
                    assert size>0
                    payload=packed.raw[:size];flags|=2
                sock.sendall(struct.pack('!IIQ',len(payload),flags,pts)+(b'' if shared else payload))
                size,reply_flags,reply_pts=struct.unpack('!IIQ',read(sock,16))
                assert 0<size<=32*1024*1024 and not reply_flags&~1 and reply_pts==pts
                packet=read(sock,size)
                nal_types=[part[0]&31 for part in re.split(b'\x00\x00\x00?\x01',packet) if part]
                assert any(t in (1,5) for t in nal_types),'missing H264 slice'
                if flags&1:
                    assert reply_flags==1 and 5 in nal_types,'requested frame is not IDR'
                    assert 7 in nal_types and 8 in nal_types,'IDR lacks SPS/PPS'
                sizes.append(size);keys.append(reply_flags);output.write(packet)
        probe=json.loads(subprocess.check_output(['ffprobe','-v','error','-count_frames',
          '-select_streams','v:0','-show_entries','stream=codec_name,width,height,nb_read_frames',
          '-of','json',str(path)],text=True))['streams'][0]
        assert probe=={'codec_name':'h264','width':width,'height':height,'nb_read_frames':'12'},probe
        subprocess.run(['ffmpeg','-v','error','-xerror','-i',str(path),'-f','null','-'],check=True)
        results.append({'name':name,'sizes':sizes,'keyframes':keys,'probe':probe})
        if shared:time.sleep(.1)
    if shared_memory is not None:
        init=b'OKVAAPI1'+token+struct.pack('!9I',640,480,30,15,22,0,0x80000001,12,48)
        with socket.create_connection(address,timeout=5) as owner:
            owner.sendall(init);assert read(owner,16)==bytes(16)
            with socket.create_connection(address,timeout=5) as intruder:
                intruder.sendall(init);size,flags,pts=struct.unpack('!IIQ',read(intruder,16))
                assert flags==0x80000000 and size<256,'shared slot admitted multiple owners'
                read(intruder,size)
        shared_memory.close()
    (args.output_dir/'results.json').write_text(json.dumps(results,indent=2))
    print(json.dumps({'passed':True,'streams':len(results),'decoded_frames':len(results)*12,
                      'rejected':['wrong-token','oversized-geometry','invalid-lz4']}))


if __name__=='__main__':main()
