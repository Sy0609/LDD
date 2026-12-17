#!/bin/sh
# run_tests.sh - chay toan bo bo test cua sbpipe.
#
#   ./run_tests.sh                      # driver chinh: ../driver/sbpipe.ko
#   KO=../driver/build/fault1/sbpipe.ko ./run_tests.sh
#   STRESS_SECS=120 ./run_tests.sh
#
# Tra ve ma thoat 0 khi va chi khi moi test case deu dat.
# Phai chay voi quyen root (insmod/rmmod). Tuong thich busybox sh.

HERE=$(cd "$(dirname "$0")" && pwd)
KO=${KO:-$HERE/../driver/sbpipe.ko}
BIN=${BIN:-$HERE/sbpipe_test}
STRESS_SECS=${STRESS_SECS:-60}
ATOMIC_SECS=${ATOMIC_SECS:-10}
STREAM_MB=${STREAM_MB:-8}

# moi dong khop mau nay trong dmesg deu tinh la test khong dat
DMESG_BAD='Oops|BUG:|WARNING:|Call trace:|Call Trace:|KASAN|possible circular|possible recursive|inconsistent lock|INFO: task|sleeping function called|scheduling while atomic|soft lockup|hard LOCKUP|kernel BUG|refcount_t:|list_add corruption|list_del corruption'

PASS=0
FAIL=0
SUMMARY=""

say() { echo "$*"; }

dmesg_bad_count() { dmesg | grep -cE "$DMESG_BAD"; }

# record <ma> <mo ta> <ket qua 0/khac 0> <so dong dmesg loi truoc test>
record() {
	id=$1; desc=$2; rc=$3; before=$4
	after=$(dmesg_bad_count)
	if [ "$after" -gt "$before" ]; then
		say "[$id]   dmesg co $((after - before)) dong loi moi:"
		dmesg | grep -E "$DMESG_BAD" | tail -n $((after - before)) | sed 's/^/        /'
		rc=1
	fi
	if [ "$rc" -eq 0 ]; then
		PASS=$((PASS + 1)); verdict=PASS
	else
		FAIL=$((FAIL + 1)); verdict=FAIL
	fi
	SUMMARY="$SUMMARY$(printf '%-5s %-4s %s' "$id" "$verdict" "$desc")
"
	say "[$id] => $verdict"
	say ""
}

# run_c <ma> <mo ta> <testcase> [tham so]
run_c() {
	id=$1; desc=$2; shift 2
	say "==== $id: $desc ===="
	b=$(dmesg_bad_count)
	"$BIN" "$@"
	record "$id" "$desc" $? "$b"
}

load() {
	insmod "$KO" "$@"
}

unload() {
	rmmod sbpipe 2>/dev/null
}

# ---------------------------------------------------------------------
say "################ sbpipe test suite ################"
say "date      : $(date)"
say "uname -r  : $(uname -r)"
say "uname -m  : $(uname -m)"
say "nproc     : $(nproc 2>/dev/null || grep -c ^processor /proc/cpuinfo)"
say "module    : $KO"
say "stress    : ${STRESS_SECS}s, atomic: ${ATOMIC_SECS}s, stream: ${STREAM_MB} MiB"
if [ -r /proc/config.gz ]; then
	say "kernel debug options:"
	zcat /proc/config.gz | grep -E '^CONFIG_(PROVE_LOCKING|DEBUG_ATOMIC_SLEEP|DEBUG_MUTEXES|DEBUG_SPINLOCK|KASAN|KASAN_GENERIC|DETECT_HUNG_TASK|SOFTLOCKUP_DETECTOR|DEBUG_LIST)=' | sed 's/^/    /'
fi
say ""

if [ "$(id -u)" -ne 0 ]; then
	say "can quyen root"; exit 1
fi
if [ ! -x "$BIN" ] || [ ! -r "$KO" ]; then
	say "khong tim thay $BIN hoac $KO"; exit 1
fi

unload
# khong xoa dmesg: moi test so sanh so dong loi truoc/sau, TC16 xet toan bo tu luc boot
dmesg -n 4 2>/dev/null

# ---------------------------------------------------------------------
say "==== TC01: nap module, tao /dev/sbpipe0 va /dev/sbpipe1 ===="
b=$(dmesg_bad_count)
rc=0
load || rc=1
sleep 1
for n in 0 1; do
	if [ -c /dev/sbpipe$n ]; then
		say "[TC01]   ok   : /dev/sbpipe$n la character device ($(cat /sys/class/sbpipe/sbpipe$n/dev))"
	else
		say "[TC01]   FAIL : thieu /dev/sbpipe$n"; rc=1
	fi
done
maj=$(awk '$2 == "sbpipe" { print $1 }' /proc/devices)
d0=$(cat /sys/class/sbpipe/sbpipe0/dev 2>/dev/null)
d1=$(cat /sys/class/sbpipe/sbpipe1/dev 2>/dev/null)
if [ -n "$maj" ] && [ "$d0" = "$maj:0" ] && [ "$d1" = "$maj:1" ]; then
	say "[TC01]   ok   : major dong $maj trong /proc/devices, minor 0 va 1"
else
	say "[TC01]   FAIL : major/minor khong khop (proc=$maj d0=$d0 d1=$d1)"; rc=1
fi
dmesg | grep 'sbpipe: registered' | sed 's/^/        /'
record TC01 "nap module, hai thiet bi tu tao, major dong" $rc "$b"

run_c TC02 "lseek() tra ve ESPIPE (stream_open)"               lseek
run_c TC03 "read() co du lieu: FIFO, toi da so byte yeu cau"   read_fifo
run_c TC04 "read() rong, con writer: ngu den khi co du lieu"   read_block
run_c TC05 "read() rong, khong con writer: tra ve 0"           read_eof
run_c TC06 "write() con cho: ghi nhieu nhat co the"            write_partial
run_c TC07 "write() buffer day: ngu den khi co cho"            write_block
run_c TC08 "write() <= 64 byte khong xen ke (4 writer)"        atomic "$ATOMIC_SECS"
run_c TC09 "O_NONBLOCK: tra ve EAGAIN"                         nonblock
run_c TC10 "tin hieu khi dang ngu: ERESTARTSYS"                signal
run_c TC11 "con tro user loi: EFAULT, buffer khong doi"        efault
run_c TC12 "poll(): POLLIN/POLLOUT va danh thuc"               poll
run_c TC15 "khong ngu khi giu lock ma ben danh thuc can"       nosleep_lock
run_c TC17 "hai thiet bi khong dung chung trang thai"          independent
run_c TC18 "luong ${STREAM_MB} MiB, kich thuoc ngau nhien, FIFO" stream "$STREAM_MB"
run_c TC14 "stress 4 writer + 4 reader, ${STRESS_SECS}s"      stress "$STRESS_SECS"

# ---------------------------------------------------------------------
say "==== TC19: tham so module capacity ===="
b=$(dmesg_bad_count)
rc=0
unload
if load capacity=128; then
	"$BIN" capacity 128 || rc=1
	unload
else
	say "[TC19]   FAIL : insmod capacity=128 that bai"; rc=1
fi
if load capacity=10 2>/dev/null; then
	say "[TC19]   FAIL : insmod capacity=10 le ra phai bi tu choi"; rc=1
	unload
else
	say "[TC19]   ok   : insmod capacity=10 bi tu choi"
	dmesg | grep 'capacity=10' | sed 's/^/        /'
fi
if [ -e /dev/sbpipe0 ] || grep -q sbpipe /proc/devices; then
	say "[TC19]   FAIL : con sot tai nguyen sau khi init that bai"; rc=1
else
	say "[TC19]   ok   : init that bai khong de lai node/major"
fi
load || rc=1
record TC19 "tham so capacity; capacity sai bi tu choi" $rc "$b"

# ---------------------------------------------------------------------
say "==== TC13: rmmod khi con file dang mo ===="
b=$(dmesg_bad_count)
rc=0
exec 3</dev/sbpipe0
if rmmod sbpipe 2>/tmp/rmmod.err; then
	say "[TC13]   FAIL : rmmod thanh cong du fd 3 van mo"; rc=1
else
	say "[TC13]   ok   : rmmod bi tu choi: $(cat /tmp/rmmod.err)"
fi
grep -q '^sbpipe ' /proc/modules && say "[TC13]   ok   : module van con: $(grep '^sbpipe ' /proc/modules)"
exec 3<&-
if rmmod sbpipe; then
	say "[TC13]   ok   : dong fd roi rmmod thanh cong"
else
	say "[TC13]   FAIL : rmmod that bai sau khi dong fd"; rc=1
fi
for p in /dev/sbpipe0 /dev/sbpipe1 /sys/class/sbpipe /sys/module/sbpipe; do
	if [ -e "$p" ]; then
		say "[TC13]   FAIL : $p van ton tai"; rc=1
	fi
done
if grep -q sbpipe /proc/devices || grep -q '^sbpipe ' /proc/modules; then
	say "[TC13]   FAIL : sbpipe van con trong /proc/devices hoac /proc/modules"; rc=1
else
	say "[TC13]   ok   : khong con node, class, major, module"
fi
dmesg | grep 'sbpipe: unregistered' | tail -n 1 | sed 's/^/        /'
record TC13 "rmmod bi tu choi khi con fd; go sach sau khi dong" $rc "$b"

# ---------------------------------------------------------------------
say "==== TC16: dmesg toan bo lan chay ===="
n=$(dmesg_bad_count)
if [ "$n" -eq 0 ]; then
	say "[TC16]   ok   : khong co oops/BUG/WARNING/lockdep/KASAN trong dmesg"
	rc=0
else
	say "[TC16]   FAIL : $n dong loi trong dmesg"
	rc=1
fi
record TC16 "dmesg sach trong suot qua trinh kiem thu" $rc 0

say "################ TONG KET ################"
printf '%s' "$SUMMARY"
say "dat: $PASS   khong dat: $FAIL"
if [ "$FAIL" -eq 0 ]; then
	say "KET QUA: TAT CA DAT"
	exit 0
fi
say "KET QUA: CO TEST KHONG DAT"
exit 1
