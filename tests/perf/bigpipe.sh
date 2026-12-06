head -c 33554432 /dev/urandom > /root/rw32; cat /root/rw32 > /dev/null
o=""
for i in $(seq 12); do s=$(date +%s%N); cat /root/rw32 /root/rw32 /root/rw32 /root/rw32 | cat > /dev/null; e=$(date +%s%N); o="$o $(( (e-s)/1000000 ))"; done
echo "cat|cat 128MB ms:$o"
o=""
for i in $(seq 12); do s=$(date +%s%N); dd if=/root/rw32 bs=64k 2>/dev/null | dd of=/dev/null bs=64k 2>/dev/null; e=$(date +%s%N); o="$o $(( (e-s)/1000000 ))"; done
echo "dd64k|dd64k 32MB ms:$o"
rm -f /root/rw32