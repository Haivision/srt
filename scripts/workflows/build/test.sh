#!/bin/bash

# Usage: test.sh [dir] [options]
# Options supported:
# -coregdb on  (Linux only: set up core dumps and print a backtrace with gdb on failure; requires sudo and gdb)
# -ipv6 on     (when off, runs ./test-srt -disable-ipv6 directly instead of ctest)

OPTMATCH="-*"
if [[ "$1" == $OPTMATCH ]]; then
	DIR=.
else
	DIR=$1
	shift
fi
OPTIONS=$*

HERE=`dirname $0`
source $HERE/../options.sh.src

function is_linux()
{
	if [[ "`uname`" != "Linux" ]]; then
		return 1
	fi
	return 0
}

COREGDB=0
if is_linux && [[ $(cmake_OFF $(get-opt -coregdb $OPTIONS)) == ON ]]; then
	COREGDB=1
fi

if (( $COREGDB )); then
	echo "core.%e" | sudo tee /proc/sys/kernel/core_pattern
	ulimit -c unlimited
fi

cd $DIR || exit 1

if [[ $(cmake_OFF $(get-opt -ipv6 $OPTIONS)) == OFF ]]; then
	./test-srt -disable-ipv6
else
	ctest --extra-verbose
fi
SUCCESS=$?

if (( $COREGDB )); then
    if [[ -f core.test-srt ]]; then
		gdb -batch ./test-srt -c core.test-srt -ex bt -ex "info thread" -ex quit
	else
		echo "NO CORE - NO CRY!"
	fi
fi

# Propagate the status
test $SUCCESS == 0
