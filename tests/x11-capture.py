#!/usr/bin/env python3
"""Exercise the actual fixture's capture binary and X server, including SHM IPC."""
import argparse
from pathlib import Path
import os
import struct
import subprocess
import tempfile
import time


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image',default='onekvm-sim-desktop:build')
    args=parser.parse_args()
    name='onekvm-capture-test-'+str(os.getpid())
    def run(*command):return subprocess.check_output(command,text=True,stderr=subprocess.STDOUT,timeout=20)
    def inside(*command):return run('docker','exec',name,*command)
    def shell(command):return inside('/bin/sh','-c',command)
    def wait_for(test):
        deadline=time.monotonic()+5
        while time.monotonic()<deadline:
            if test():return
            time.sleep(.05)
        raise AssertionError('capture lifecycle timed out')
    def exists(path):return shell('test -e '+path+' && printf yes || true')=='yes'
    def ipc_count():return len(inside('cat','/proc/sysvipc/shm').strip().splitlines())-1
    run('docker','run','-d','--name',name,'--entrypoint','/bin/sh',args.image,'-c','exec sleep 300')
    try:
        with tempfile.TemporaryDirectory(prefix='onekvm-capture-') as directory:
            for index,shared in enumerate([True,False]):
                width,height=(640,480) if shared else (800,600)
                shell(f'Xvfb :9 -ac -noreset -nolisten tcp -screen 0 {width}x{height}x24 >/tmp/x.log 2>&1 & echo $! >/tmp/x.pid')
                wait_for(lambda:exists('/tmp/.X11-unix/X9'))
                inside('env','DISPLAY=:9','xsetroot','-solid','#aa3300')
                shell('sim-capture --display :9 --output /tmp/capture.xwd --fps 30 '+('' if shared else '--no-shm')+' >/tmp/capture.log 2>&1 & echo $! >/tmp/capture.pid')
                wait_for(lambda:exists('/tmp/capture.xwd'))
                time.sleep(.15)
                if shared:assert ipc_count()==1,'SHM segment was not attached'
                else:assert ipc_count()==0,'non-SHM path allocated SHM'
                path=Path(directory)/f'frame-{index}.xwd'
                run('docker','cp',name+':/tmp/capture.xwd',str(path))
                frame=path.read_bytes();header=struct.unpack('!25I',frame[:100])
                assert header[0]==104 and header[4:6]==(width,height) and header[11]==32,header
                offset=header[0]+8*header[12]+8*4
                assert frame[offset:offset+3]==bytes([0,0x33,0xaa]),frame[offset:offset+4]
                inside('env','DISPLAY=:9','xsetroot','-solid','#1278bc');time.sleep(.15)
                run('docker','cp',name+':/tmp/capture.xwd',str(path));frame=path.read_bytes()
                assert frame[offset:offset+3]==bytes([0xbc,0x78,0x12]),frame[offset:offset+4]
                log=inside('cat','/tmp/capture.log')
                assert ('MIT-SHM' if shared else 'XGetImage') in log,log
                if shared:
                    shell('kill -TERM $(cat /tmp/capture.pid)')
                    wait_for(lambda:not exists('/tmp/capture.xwd'))
                    assert ipc_count()==0,'SHM leaked after orderly exit'
                    shell('kill -TERM $(cat /tmp/x.pid)')
                else:
                    shell('kill -TERM $(cat /tmp/x.pid)')
                    wait_for(lambda:not exists('/tmp/capture.xwd'))
                wait_for(lambda:not exists('/tmp/.X11-unix/X9'))
                print(f'PASS {width}x{height} '+('MIT-SHM / clean shutdown' if shared else 'XGetImage / X server loss'),flush=True)
        print('PASS header geometry, actual changed pixels, cursor-safe capture, SHM cleanup, file removal')
    finally:
        run('docker','stop','--time','2',name)
        run('docker','rm',name)


if __name__=='__main__':main()
