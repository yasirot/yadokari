#!/usr/bin/env python3
# 今のネットワークの名前空間で、netfilter (iptables の表と nfnetlink) と tc に届くか。
# 届かなければ EPERM、届けば ENOENT (名前の無い表) か応答。一般ユーザーが作ったユーザー名前空間の中からも、WSL2 と同じく
# 届くのが正しい (LKL のパッチで一度断ったが外した。前の番号で 0042。docs/security.md)
import errno, os, socket, struct

def ipt():
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_RAW, socket.IPPROTO_RAW)
    except OSError as e:
        return 'raw-' + errno.errorcode.get(e.errno, str(e.errno))  # 初めの名前空間の raw は Windows のソケット (使えない)
    try:
        s.getsockopt(socket.IPPROTO_IP, 64, 84)  # IPT_SO_GET_INFO (名前は空の表)
        return 'ok'
    except OSError as e:
        return errno.errorcode.get(e.errno, str(e.errno))

def nl(proto, mtype, flags, payload=b''):
    s = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, proto)
    msg = struct.pack('=LHHLL', 16 + len(payload), mtype, flags, 1, 0) + payload
    s.send(msg)
    r = s.recv(65536)
    ln, t, fl, seq, pid = struct.unpack('=LHHLL', r[:16])
    if t == 2:  # NLMSG_ERROR
        err = struct.unpack('=i', r[16:20])[0]
        return 'ok' if err == 0 else errno.errorcode.get(-err, str(err))
    return 'ok'

def nft():
    # NFNL_SUBSYS_NFTABLES (10) << 8 | NFT_MSG_GETTABLE (1)、NLM_F_REQUEST | NLM_F_DUMP、nfgenmsg (AF_UNSPEC)
    return nl(12, (10 << 8) | 1, 1 | 0x300, struct.pack('=BBH', 0, 0, 0))

def tc():
    # RTM_NEWQDISC (36)、NLM_F_REQUEST | NLM_F_CREATE、tcmsg の ifindex 0 (無いインターフェース)
    return nl(0, 36, 1 | 0x400 | 4, struct.pack('=BxxxiIII', 0, 0, 0, 0xffffffff, 0))

print(f'uid={os.getuid()} iptables={ipt()} nftables={nft()} tc={tc()}')
