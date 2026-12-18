#! /bin/sh
# fake.sh -- sousctl against tests/fakecooker.c, a pretend cooker on 127.0.0.1:6668.
#     sh tests/fake.sh ./sousctl ./fakecooker          the quick cases (make check)
#     sh tests/fake.sh ./sousctl ./fakecooker slow     the slow ones too (make check-slow)
# Each run writes in a new directory under test_fake.d, which this script never deletes:
# make clean does.  It stops every fake it starts, by its own process id.  When port 6668
# is taken it skips, with exit status 77.
#
# ck pins what sousctl does today; xf states what it should do where it does not yet (an
# expected failure: when a fix makes it pass, it is reported XPASS and fails the run).
prog=$1
fake=$2
slow=$3
mkdir -p test_fake.d || exit 2
t=$(mktemp -d test_fake.d/run.XXXXXX) || exit 2
t=$(cd "$t" && pwd)
mkdir "$t/rt"
conf=$(cd "$(dirname "$0")" && pwd)/fake.conf
key=0123456789abcdef
export XDG_RUNTIME_DIR="$t/rt"
n=0 bad=0 xfail=0 run=0

ck() {   # ck WHAT COMMAND...
	what=$1; shift; n=$((n + 1))
	if "$@" >/dev/null 2>&1; then echo "  ok    $what"; else echo "  FAIL  $what"; bad=$((bad + 1)); fi
}
xf() {
	what=$1; shift; n=$((n + 1))
	if "$@" >/dev/null 2>&1; then echo "  XPASS $what (fixed: move it to ck)"; bad=$((bad + 1))
	else echo "  xfail $what"; xfail=$((xfail + 1)); fi
}
# fake ARGS...: a new fake cooker, its requests in $log; 0 when it listens.  It ends itself
# after 15 minutes, in case this script is killed before it stops it.
fake() {
	run=$((run + 1))
	log="$t/fake$run.log"
	"$fake" -k $key -l "$log" -t 900 "$@" > "$t/fake$run.out" 2>&1 &
	fakepid=$!
	i=0
	while [ $i -lt 50 ]; do
		grep -q ready "$t/fake$run.out" 2>/dev/null && return 0
		kill -0 $fakepid 2>/dev/null || return 1
		sleep 0.1
		i=$((i + 1))
	done
	return 1
}
stopfake() { kill $fakepid 2>/dev/null; wait $fakepid 2>/dev/null; }
sc() { "$prog" -c "$conf" "$@" > "$t/out" 2>&1; echo $? > "$t/exit"; }
exits() { [ "$(cat "$t/exit")" = "$1" ]; }
said() { grep -q -- "$1" "$t/out"; }
logged() { grep -q -- "$1" "$log"; }
# the CONTROL lines of the log, in order, one word: "101=true 103=500 101=false"
controls() { sed -n 's/^CONTROL //p' "$log" | tr '\n' ' '; }

if ! fake; then
	echo "port 6668 is taken (or the fake would not start): skipped"
	exit 77
fi
echo "status, read"
sc status
ck "status: exit 0" exits 0
ck "  the water and the target" sh -c "grep -q 'Current: *20.0 C' '$t/out' && grep -q 'Target: *50.0 C' '$t/out'"
ck "  read only: no CONTROL" sh -c "! grep -q CONTROL '$log'"
sc read
ck "read: 20.0 C" said "20.0"
stopfake

echo "temp"
fake -w 300
sc temp 55C
ck "temp 55C: exit 0" exits 0
ck "  on, then the target" sh -c "[ \"\$(sed -n 's/^CONTROL //p' '$log' | head -n 2 | tr '\n' ' ')\" = '101=true 103=550 ' ]"
ck "  read back" sh -c "sed -n '/103=550/,\$p' '$log' | grep -q QUERY"
ck "  alone, it leaves the cooker heating (as sousctl(1) says)" sh -c "! grep -q '101=false' '$log'"
stopfake

echo "a target the cooker drops"
fake -d 2
sc temp 55C
ck "temp 55C, the first two writes dropped: exit 0" exits 0
ck "  sent three times" sh -c "[ \$(grep -c '103=550' '$log') -eq 3 ]"
ck "  no ALARM" sh -c "! grep -q ALARM '$t/out'"
stopfake

echo "off"
fake
sc off
ck "off: exit 0" exits 0
ck "  101=false" logged "101=false"
stopfake

echo "off in Fahrenheit mode (108=false must not spoof 101=false)"
fake -F -o 2
sc temp 50C off
ck "off in F mode, first two offs dropped: exit 0" exits 0
ck "  101=false sent three times" sh -c "[ \$(grep -c '101=false' '$log') -eq 3 ]"
ck "  power off confirmed" said "power off — confirmed"
stopfake

echo "a hold, and the lock"
fake
"$prog" -c "$conf" hold 50C 0:05 > "$t/hold.out" 2>&1 &
holdpid=$!
sleep 3
sc status
ck "status during a hold: refused, exit 1" exits 1
ck "  names the holder" said "pid $holdpid"
sc peek
ck "peek during a hold: exit 0" exits 0
ck "  says another runs" said "is controlling this cooker"
wait $holdpid
holdexit=$?
ck "the hold: exit 0" [ $holdexit -eq 0 ]
ck "  on, the target, the cooker's timer, off at the end" sh -c "c=\$(sed -n 's/^CONTROL //p' '$log' | tr '\n' ' '); case \"\$c\" in '101=true 103=500 105='*'101=false ') exit 0;; esac; exit 1"
ck "  power off confirmed" grep -q 'power off — confirmed' "$t/hold.out"
stopfake

echo "^C in a hold"
fake
"$prog" -c "$conf" hold 50C 1:00 > "$t/int.out" 2>&1 &
holdpid=$!
sleep 8
kill -TERM $holdpid
wait $holdpid
intexit=$?
ck "SIGTERM: the cooker off" sh -c "sed -n 's/^CONTROL //p' '$log' | tail -n 1 | grep -q '101=false'"
ck "  confirmed" grep -q 'power off — confirmed' "$t/int.out"
ck "  exit status 143 (128 + SIGTERM)" [ $intexit -eq 143 ]
stopfake

echo "^C, and the cooker drops the first two offs"
fake -o 2
"$prog" -c "$conf" hold 50C 1:00 > "$t/int2.out" 2>&1 &
holdpid=$!
sleep 8
kill -TERM $holdpid
wait $holdpid
ck "SIGTERM: off is sent again until the cooker takes it" sh -c "[ \$(grep -c '101=false' '$log') -ge 3 ]"
ck "  confirmed" grep -q 'power off — confirmed' "$t/int2.out"
stopfake

echo "a ramp, and a sousctl that dies (the guard, POLICIES 2)"
fake
"$prog" -c "$conf" ramp 20C 30C 10:00 > "$t/guard.out" 2>&1 &
gpid=$!
sleep 5
kill -KILL $gpid                # a crash: no handler runs
wait $gpid 2>/dev/null
ck "the cooker's timer was set to 10 minutes in the ramp, before the crash" sh -c "grep -q '^CONTROL 105=10\$' '$log'"
ck "  after the power on, before any other write of it" sh -c "[ \"\$(grep -c '105=' '$log')\" -eq 1 ] && [ \"\$(sed -n 's/^CONTROL //p' '$log' | head -n 1)\" = '101=true' ]"
ck "  and nothing turned the cooker off (the crash left it to the timer)" sh -c "! grep -q '101=false' '$log'"
stopfake

echo "a hold keeps its own timer, not the guard's"
fake
sc ramp 20C 21C 0:20 hold 21C 0:40
ck "ramp then hold: exit 0" exits 0
ck "  the timer's last write is the hold's, 1 minute" sh -c "[ \"\$(sed -n 's/^CONTROL 105=//p' '$log' | tail -n 1)\" = 1 ]"
stopfake

echo "E2, low water, in a ramp: recovered at once, not at the end of the phase"
fake -w 200 -r 3 -e 3
sc ramp 20C 22C 1:20
ck "the ramp: exit 0" exits 0
ck "  E2 came" logged "E2"
ck "  the next write after E2 is the power off of the recovery, not a target" sh -c "sed -n '/^E2/,\$p' '$log' | grep CONTROL | head -n 1 | grep -q '101=false'"
ck "  turned on again (the probe)" sh -c "sed -n '/^E2/,\$p' '$log' | grep -q '101=true'"
ck "  says so" said "probe successful"
stopfake

echo "-s: straight to the target, no ramp"
fake -w 200 -r 3
sc hold 25C 0:05
ck "without -s the target is led by the water (a write under 25.0 C)" sh -c "sed -n 's/^CONTROL 103=//p' '$log' | awk '\$1 < 250 { found = 1 } END { exit !found }'"
stopfake
fake -w 200 -r 3
sc -s hold 25C 0:05
ck "-s hold 25C: exit 0" exits 0
ck "  the first target is 25.0 C at once" sh -c "[ \"\$(sed -n 's/^CONTROL 103=//p' '$log' | head -n 1)\" = 250 ]"
ck "  and no other target was ever written" sh -c "[ \"\$(sed -n 's/^CONTROL 103=//p' '$log' | sort -u)\" = 250 ]"
stopfake

echo "^C while the cooker is gone"
fake -r 1
"$prog" -c "$conf" temp 50C hold 50C 1:00 > "$t/gone.out" 2>&1 &
gonepid=$!
sleep 4
stopfake                        # the cooker is gone: every read fails
sleep 3
kill -TERM $gonepid
i=0
while kill -0 $gonepid 2>/dev/null && [ $i -lt 180 ]; do sleep 1; i=$((i + 1)); done
ck "SIGTERM with the cooker gone: sousctl ends (within 3 minutes)" sh -c "! kill -0 $gonepid 2>/dev/null"
kill -KILL $gonepid 2>/dev/null
wait $gonepid 2>/dev/null
goneexit=$?
ck "  exit status 143" [ $goneexit -eq 143 ]

echo "circulate"
fake -w 400
sc circulate 0:05
ck "circulate 0:05: exit 0" exits 0
ck "  the target under the water before the power" sh -c "[ \"\$(sed -n 's/^CONTROL //p' '$log' | head -n 2 | tr '\n' ' ')\" = '103=0 101=true ' ]"
ck "  says no heat" said "no heat"
ck "  off at the end" sh -c "sed -n 's/^CONTROL //p' '$log' | tail -n 1 | grep -q '101=false'"
stopfake

echo "the order of a chain"
fake
sc hold 50C 0:02 off
ck "hold 50C 0:02 off: exit 0" exits 0
ck "  runs in the order written: the cooker on before it is turned off" sh -c "sed -n 's/^CONTROL //p' '$log' | head -n 1 | grep -q '101=true'"
ck "  and off at the end, once the hold is done" sh -c "sed -n 's/^CONTROL //p' '$log' | tail -n 1 | grep -q '101=false'"
stopfake

echo "a bad chain touches nothing"
fake
sc status hold 50C 0:02 hold 99C 0:02
ck "a bad step at the end: exit 1" exits 1
ck "  nothing sent, not even the status first" sh -c "! grep -q 'QUERY\|CONTROL' '$log'"
stopfake

if [ "$slow" = slow ]; then
	echo "a target the cooker never takes (slow)"
	fake -d -1
	sc temp 55C
	ck "temp 55C, every write dropped: exit 1" exits 1
	ck "  ALARM" said "ALARM"
	ck "  the cooker off" sh -c "sed -n 's/^CONTROL //p' '$log' | tail -n 1 | grep -q '101=false'"
	stopfake

	echo "the cooker vanishes during a wait (slow)"
	fake -r 1
	"$prog" -c "$conf" hold 50C 3:00 > "$t/vanish.out" 2>&1 &
	vpid=$!
	sleep 6
	stopfake                        # gone for good
	i=0
	while kill -0 $vpid 2>/dev/null && [ $i -lt 420 ]; do sleep 1; i=$((i + 1)); done
	ck "sousctl gives up within 7 minutes" sh -c "! kill -0 $vpid 2>/dev/null"
	kill -KILL $vpid 2>/dev/null
	wait $vpid 2>/dev/null
	vexit=$?
	ck "  exit 1" [ $vexit -eq 1 ]
	ck "  ALARM: not answered" grep -q 'has not answered for' "$t/vanish.out"

	echo "a ramp the water lags (slow)"
	fake -w 200 -r 3
	sc ramp 20C 25C 1:00
	ck "ramp 20C 25C 1:00: exit 0" exits 0
	ck "  the target moved every 20 s (4 writes or more)" sh -c "[ \$(grep -c '^CONTROL 103=' '$log') -ge 4 ]"
	ck "  never above the end" sh -c "! sed -n 's/^CONTROL 103=//p' '$log' | awk '\$1 > 250 { bad = 1 } END { exit !bad }'"
	ck "  led by the water: a target under the schedule's 21.7 C at the first step" sh -c "sed -n 's/^CONTROL 103=//p' '$log' | sed -n 2p | awk '{ exit !(\$1 < 217) }'"
	ck "  the windup reset: a target lowered, then raised again" sh -c "sed -n 's/^CONTROL 103=//p' '$log' | awk 'NR > 1 && \$1 < p { down = 1 } down && \$1 > p { up = 1 } { p = \$1 } END { exit !up }'"
	ck "  says so" said "to clear the cooker's windup"
	ck "  the last target is the end, 25.0 C" sh -c "[ \"\$(sed -n 's/^CONTROL 103=//p' '$log' | tail -n 1)\" = 250 ]"
	stopfake

	echo "E2, low water, in a hold (slow)"
	fake -e 2
	sc hold 50C 0:05
	ck "the hold: exit 0" exits 0
	ck "  E2 came" logged "E2"
	ck "  turned on again after it" sh -c "sed -n '/^E2/,\$p' '$log' | grep -q '101=true'"
	ck "  off at the end" sh -c "sed -n 's/^CONTROL //p' '$log' | tail -n 1 | grep -q '101=false'"
	stopfake
fi

echo "$n checks, $bad failures, $xfail expected failures"
[ "$bad" -eq 0 ]
