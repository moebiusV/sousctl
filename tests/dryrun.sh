#! /bin/sh
# dryrun.sh -- sousctl -n (it never connects) over each chain of tests/dryrun.cases, its output,
# without the clock, compared with tests/dryrun.expected.
#     sh tests/dryrun.sh ./sousctl          the test
#     sh tests/dryrun.sh ./sousctl -w       write tests/dryrun.expected anew (then read the diff)
prog=$1
dir=$(dirname "$0")
run() {
	while IFS= read -r chain; do
		echo "== $chain"
		# shellcheck disable=SC2086
		XDG_RUNTIME_DIR=/nonexistent "$prog" -n -c "$dir/sousvide.conf" $chain 2>&1
		echo "exit $?"
	done < "$dir/dryrun.cases" | sed 's/^\[[0-9][0-9]:[0-9][0-9]:[0-9][0-9]\] //'
}
if [ "$2" = -w ]; then
	run > "$dir/dryrun.expected"
	exit 0
fi
out=$(run)
n=$(grep -c . "$dir/dryrun.cases")
if [ "$out" = "$(cat "$dir/dryrun.expected")" ]; then
	echo "$n chains, 0 differ"
else
	echo "$out" | diff "$dir/dryrun.expected" - 
	echo "$n chains: the output differs (above)"
	exit 1
fi
