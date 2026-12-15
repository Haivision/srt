#!/bin/bash

# Usage: test.sh [dir] [options]
# Options supported:
# -coregdb on  (set up core dumps and print backtraces of all threads of a crashed test:
#               Linux: with gdb, requires sudo and gdb;
#               macOS: with lldb, re-signs test-srt with the get-task-allow entitlement;
#                      crash reports are also copied to <dir>/crash-reports)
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

function is_macos()
{
	if [[ "`uname`" != "Darwin" ]]; then
		return 1
	fi
	return 0
}

COREGDB=0
CORELLDB=0
if [[ $(cmake_OFF $(get-opt -coregdb $OPTIONS)) == ON ]]; then
	if is_linux; then
		COREGDB=1
	elif is_macos; then
		CORELLDB=1
	fi
fi

if (( $COREGDB )); then
	echo "core.%e" | sudo tee /proc/sys/kernel/core_pattern
	ulimit -c unlimited
fi

cd $DIR || exit 1

if (( $CORELLDB )); then
	# macOS writes cores as /cores/core.<pid>, but since macOS 12 only for
	# executables that have the get-task-allow entitlement.
	ulimit -c unlimited
	if [[ ! -w /cores ]]; then
		sudo chmod 1777 /cores
	fi
	rm -f core.entitlements
	/usr/libexec/PlistBuddy -c "Add :com.apple.security.get-task-allow bool true" core.entitlements
	if ! codesign -s - -f --entitlements core.entitlements ./test-srt; then
		echo "WARNING: failed to add get-task-allow entitlement; core dumps may not be generated"
	fi
	rm -rf crash-reports
	touch core.timestamp
fi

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

if (( $CORELLDB )); then
	CORES=$(find /cores -maxdepth 1 -name 'core.*' -newer core.timestamp 2>/dev/null)
	if [[ -n "$CORES" ]]; then
		for core in $CORES; do
			# The pid and time allow matching it with the crashed test in the ctest log.
			echo "=== BACKTRACE FROM: $(ls -lT $core)"
			lldb --batch -c $core -o "thread backtrace all" ./test-srt
			# A macOS core takes gigabytes; don't let it fill up the disk.
			rm -f $core
		done
	else
		echo "NO CORE - NO CRY!"
	fi

	# Reports from ReportCrash are written independently on cores and
	# contain the backtraces too, so they are a fallback if cores failed.
	# They are written asynchronously, so give it time if the last test crashed.
	if [[ $SUCCESS != 0 ]]; then
		sleep 5
		mkdir -p crash-reports
		find ~/Library/Logs/DiagnosticReports -maxdepth 1 -name 'test-srt*' -newer core.timestamp -exec cp {} crash-reports/ \; 2>/dev/null
		ls -l crash-reports
	fi
fi

# Propagate the status
test $SUCCESS == 0
