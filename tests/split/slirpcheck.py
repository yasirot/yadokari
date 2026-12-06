#!/usr/bin/env python3
# eth0 (libslirp) を通る通信: カーネル自身の番地 10.0.2.15 に bind してからつなぐと、ソケットは LKL の TCP/IP になり
# (パッチ 0006)、eth0 の既定の経路 (10.0.2.2) から libslirp を通って外に出る。名前は slirp の DNS (10.0.2.3) で引く
import socket
s = socket.socket()
s.bind(("10.0.2.15", 0))
s.settimeout(10)
s.connect(("1.1.1.1", 80))
s.send(b"HEAD / HTTP/1.0\r\nHost: one.one.one.one\r\n\r\n")
print("tcp via slirp:", s.recv(40))
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
u.bind(("10.0.2.15", 0))
u.settimeout(5)
u.sendto(bytes.fromhex("123401000001000000000000076578616d706c6503636f6d0000010001"), ("10.0.2.3", 53))
print("dns via slirp:", len(u.recv(512)), "bytes")
