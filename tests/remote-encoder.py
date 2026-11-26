#!/usr/bin/env python3
"""Native client contract tests with independently framed, faulting TCP peers."""
import ctypes as C
import os
from pathlib import Path
import random
import shlex
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest

ROOT=Path(__file__).resolve().parents[1]
class Config(C.Structure):
    _fields_=[('size',C.c_uint32),('codec',C.c_uint32),('quality',C.c_double),
              ('gop',C.c_int32),('fps',C.c_int32),('bitrate',C.c_int32),
              ('qp',C.c_int32),('qmin',C.c_int32),('qmax',C.c_int32)]
class Frame(C.Structure):
    _fields_=[('size',C.c_uint32),('data',C.c_void_p),('length',C.c_uint64),
              ('width',C.c_int32),('height',C.c_int32),('pixel',C.c_uint32),
              ('pts',C.c_uint64),('token',C.c_uint64)]
class Packet(C.Structure):
    _fields_=[('size',C.c_uint32),('data',C.c_void_p),('length',C.c_uint64),
              ('codec',C.c_uint32),('key',C.c_uint32),('pts',C.c_uint64),('duration',C.c_uint64)]
def read(s,n):
    out=b''
    while len(out)<n:
        b=s.recv(n-len(out))
        if not b:raise EOFError()
        out+=b
    return out

class RemoteEncoder(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp=tempfile.TemporaryDirectory(prefix='onekvm-remote-test-')
        cls.directory=Path(cls.tmp.name)
        lib=cls.directory/'remote.so'
        cflags=shlex.split(os.environ['LZ4_CFLAGS']) if 'LZ4_CFLAGS' in os.environ else shlex.split(subprocess.check_output(['pkg-config','--cflags','liblz4'],text=True))
        libs=shlex.split(os.environ['LZ4_LIBS']) if 'LZ4_LIBS' in os.environ else shlex.split(subprocess.check_output(['pkg-config','--libs','liblz4'],text=True))
        subprocess.run(['cc','-D_GNU_SOURCE','-std=c11','-Wall','-Wextra','-Werror','-shared','-fPIC',
          '-I'+str(ROOT/'include'),'-I'+str(ROOT/'src/common'),'-I'+str(ROOT/'src/video'),
          *cflags,str(ROOT/'src/video/remote_encoder.c'),'-lm',*libs,'-o',str(lib)],check=True)
        cls.lib=C.CDLL(str(lib))
        cls.lz4=C.CDLL('liblz4.so.1')
        cls.lz4.LZ4_decompress_safe.argtypes=[C.c_void_p,C.c_void_p,C.c_int,C.c_int]
        signatures={
          'create':[C.POINTER(Config),C.POINTER(C.c_void_p),C.c_void_p,C.c_uint32],
          'encode':[C.c_void_p,C.POINTER(Frame),C.POINTER(Packet),C.c_void_p,C.c_uint32],
          'request_keyframe':[C.c_void_p,C.c_void_p,C.c_uint32],
          'set_quality':[C.c_void_p,C.c_double,C.c_void_p,C.c_uint32],
          'reset':[C.c_void_p,C.POINTER(Config),C.c_void_p,C.c_uint32],
          'destroy':[C.c_void_p]}
        for name,args in signatures.items():getattr(cls.lib,'sim_remote_encoder_'+name).argtypes=args
        (cls.directory/'token').write_bytes(b'\x5a'*32)
    @classmethod
    def tearDownClass(cls):cls.tmp.cleanup()
    def setUp(self):
        os.environ.pop('ONEKVM_SIM_ENCODER_SHM_FILE',None)
        self.shared_path=None
        self.listener=socket.socket();self.listener.bind(('127.0.0.1',0));self.listener.listen(4)
        self.listener.settimeout(4)
        os.environ['ONEKVM_SIM_ENCODER_ENDPOINT']='127.0.0.1:'+str(self.listener.getsockname()[1])
        os.environ['ONEKVM_SIM_ENCODER_TOKEN_FILE']=str(self.directory/'token')
        self.error=C.create_string_buffer(256);self.config=Config(C.sizeof(Config),1,.5,15,30,0,0,0,0)
        self.encoder=C.c_void_p();self.peer_error=[];self.thread=None;self.configs=[];self.wire_flags=[]
        self.assertEqual(self.lib.sim_remote_encoder_create(C.byref(self.config),C.byref(self.encoder),self.error,256),0)
        self.buffer=C.create_string_buffer(bytes([64])*384)
        self.frame=Frame(C.sizeof(Frame),C.cast(self.buffer,C.c_void_p),384,16,16,1,123456789,0)
        self.packet=Packet(C.sizeof(Packet))
    def tearDown(self):
        self.lib.sim_remote_encoder_destroy(self.encoder)
        if self.thread:self.thread.join(5)
        self.listener.close()
        if self.peer_error:raise self.peer_error[0]
    def serve(self,action):
        def worker():
            try:action()
            except BaseException as e:self.peer_error.append(e)
        self.thread=threading.Thread(target=worker,daemon=True);self.thread.start()
    def accept(self):
        s,_=self.listener.accept();s.settimeout(4)
        init=read(s,76)
        self.assertEqual(init[:8],b'OKVAAPI1');self.assertEqual(init[8:40],b'\x5a'*32)
        self.configs.append(struct.unpack('!9I',init[40:]))
        s.sendall(struct.pack('!IIQ',0,0,0));return s
    def get_frame(self,s):
        size,flags,pts=struct.unpack('!IIQ',read(s,16));self.wire_flags.append(flags)
        payload=self.shared_path.read_bytes()[:size] if flags&4 else read(s,size)
        if flags&2:
            decoded=C.create_string_buffer(self.frame.length)
            self.assertEqual(self.lz4.LZ4_decompress_safe(payload,decoded,size,self.frame.length),self.frame.length)
            payload=decoded.raw
        self.assertEqual(payload,self.buffer.raw[:self.frame.length]);return flags&1,pts
    def encode(self):return self.lib.sim_remote_encoder_encode(self.encoder,C.byref(self.frame),C.byref(self.packet),self.error,256)
    def test_payload_ownership_pts_and_requested_keyframe(self):
        seen=[]
        def peer():
            with self.accept() as s:
                for i in range(3):
                    flags,pts=self.get_frame(s);seen.append(flags)
                    data=b'\0\0\0\1'+bytes([0x65 if flags else 0x41, i])
                    s.sendall(struct.pack('!IIQ',len(data),flags,pts)+data)
        self.serve(peer)
        for i in range(3):
            if i==2:self.assertEqual(self.lib.sim_remote_encoder_request_keyframe(self.encoder,self.error,256),0)
            self.assertEqual(self.encode(),0,self.error.value)
            self.assertEqual(self.packet.pts,self.frame.pts)
            self.assertEqual(C.string_at(self.packet.data,self.packet.length)[-1],i)
        self.assertEqual(seen,[1,0,1])
        self.assertEqual(self.wire_flags,[3,2,3])
    def test_incompressible_payload_uses_raw_transport(self):
        self.buffer=C.create_string_buffer(random.Random(42).randbytes(384))
        self.frame.data=C.cast(self.buffer,C.c_void_p)
        def peer():
            with self.accept() as s:
                flags,pts=self.get_frame(s)
                s.sendall(struct.pack('!IIQ',5,1,pts)+b'\0\0\0\1e')
        self.serve(peer);self.assertEqual(self.encode(),0,self.error.value)
        self.assertEqual(self.wire_flags,[1])
    def test_oversized_packet_is_rejected_before_payload_read(self):
        def peer():
            with self.accept() as s:
                self.get_frame(s);s.sendall(struct.pack('!IIQ',32*1024*1024+1,0,self.frame.pts))
        self.serve(peer);start=time.monotonic()
        self.assertNotEqual(self.encode(),0);self.assertLess(time.monotonic()-start,1)
        self.assertEqual(self.packet.length,0)
    def test_wrong_pts_is_rejected_before_payload_read(self):
        def peer():
            with self.accept() as s:
                self.get_frame(s);s.sendall(struct.pack('!IIQ',100,0,self.frame.pts+1))
        self.serve(peer);self.assertNotEqual(self.encode(),0);self.assertIn(b'timestamp',self.error.value)
    def test_host_loss_reconnects_with_fresh_keyframe(self):
        seen=[]
        def peer():
            with self.accept() as s:self.get_frame(s)
            with self.accept() as s:
                flags,pts=self.get_frame(s);seen.append(flags)
                s.sendall(struct.pack('!IIQ',5,1,pts)+b'\0\0\0\1e')
        self.serve(peer);self.assertNotEqual(self.encode(),0)
        time.sleep(1.05)
        self.assertEqual(self.encode(),0,self.error.value);self.assertEqual(seen,[1])
    def test_partial_reply_times_out_and_releases_caller(self):
        def peer():
            with self.accept() as s:
                self.get_frame(s);s.sendall(b'\0'*4);time.sleep(2.5)
        self.serve(peer);start=time.monotonic();self.assertNotEqual(self.encode(),0)
        self.assertLess(time.monotonic()-start,3)
    def test_invalid_input_never_contacts_host(self):
        self.frame.width=4098
        self.assertNotEqual(self.encode(),0)
        self.assertIn(b'4096',self.error.value)
    def test_quality_reset_and_geometry_reopen_with_idr(self):
        def peer():
            for _ in range(4):
                with self.accept() as s:
                    flags,pts=self.get_frame(s);self.assertEqual(flags,1)
                    s.sendall(struct.pack('!IIQ',5,1,pts)+b'\0\0\0\1e')
        self.serve(peer)
        self.assertEqual(self.encode(),0,self.error.value)
        self.assertEqual(self.lib.sim_remote_encoder_set_quality(self.encoder,.8,self.error,256),0)
        self.assertEqual(self.encode(),0,self.error.value)
        self.config.bitrate=2000;self.config.qp=18;self.config.qmin=12;self.config.qmax=48
        self.config.fps=25;self.config.gop=50
        self.assertEqual(self.lib.sim_remote_encoder_reset(self.encoder,C.byref(self.config),self.error,256),0)
        self.assertEqual(self.encode(),0,self.error.value)
        self.buffer=C.create_string_buffer(bytes([64])*768)
        self.frame.data=C.cast(self.buffer,C.c_void_p);self.frame.length=768
        self.frame.width=32;self.frame.pixel=2
        self.assertEqual(self.encode(),0,self.error.value)
        self.assertEqual(self.configs,[(16,16,30,15,29,0,1,0,51),
          (16,16,30,15,22,0,1,0,51),(16,16,25,50,18,2000,1,12,48),
          (32,16,25,50,18,2000,2,12,48)])
    def use_shared(self,size=400):
        self.lib.sim_remote_encoder_destroy(self.encoder)
        self.shared_path=self.directory/'shared-frames';self.shared_path.write_bytes(bytes(size))
        os.environ['ONEKVM_SIM_ENCODER_SHM_FILE']=str(self.shared_path)
        self.assertEqual(self.lib.sim_remote_encoder_create(C.byref(self.config),C.byref(self.encoder),self.error,256),0)
    def test_shared_frames_require_ack_and_do_not_send_tcp_pixels(self):
        self.use_shared()
        def peer():
            s,_=self.listener.accept();s.settimeout(2)
            with s:
                init=read(s,76);self.assertEqual(struct.unpack('!I',init[64:68])[0],0x80000001)
                self.assertEqual(self.shared_path.read_bytes(),bytes(400),'pixels written before slot ownership ACK')
                s.sendall(bytes(16))
                flags,pts=self.get_frame(s);self.assertEqual(flags,1)
                self.assertEqual(self.shared_path.read_bytes()[384:],bytes(16))
                s.sendall(struct.pack('!IIQ',5,1,pts)+b'\0\0\0\1e')
                # Pixels must not be queued after the header; a second request
                # must begin with a valid header, with fresh shared contents.
                flags,pts=self.get_frame(s);self.assertEqual(flags,0)
                s.sendall(struct.pack('!IIQ',5,0,pts)+b'\0\0\0\1A')
        self.serve(peer)
        self.assertEqual(self.encode(),0,self.error.value)
        self.buffer[0]=b'\x11';self.frame.pts+=33333333
        self.assertEqual(self.encode(),0,self.error.value)
        self.assertEqual(self.wire_flags,[5,4])
    def test_rejected_shared_reservation_does_not_touch_pixels(self):
        self.use_shared()
        def peer():
            s,_=self.listener.accept()
            with s:
                read(s,76);s.sendall(struct.pack('!IIQ',4,0x80000000,0)+b'busy')
        self.serve(peer);self.assertNotEqual(self.encode(),0)
        self.assertEqual(self.shared_path.read_bytes(),bytes(400))
    def test_small_shared_resource_is_rejected_before_connecting(self):
        self.use_shared(size=128)
        self.assertNotEqual(self.encode(),0)
        self.assertIn(b'too small',self.error.value)
        self.listener.settimeout(.1)
        with self.assertRaises(socket.timeout):self.listener.accept()
if __name__=='__main__':unittest.main()
