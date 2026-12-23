#!/usr/bin/env bash
# End-to-end tests: a real broker on a private pipe in simulation mode (only FakeLoad*/FakeGame* count, against a
# 450 MB pretend machine, timings of seconds), fake agent sessions and fake work.
#
# A fake session is a copy of FakeLoad.exe named claude.exe running --serve: the broker finds it above every command
# it runs, as it would find Claude Code. Sending it "exit" kills the session while its work keeps running.
# Every fake process holds at most 50 MB; the scenarios keep the total under 500 MB.
#
#   bash tests/integration/run.sh [scenario...]     (no arguments: all)

set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BIN="$ROOT/build/Release"
RUN="$ROOT/build/test/run-$(date +%H%M%S)-$$"
mkdir -p "$RUN"
export AGENT_BROKER_PIPE="AgentBrokerTest-$$"
LEASE_EXE="$BIN/AgentLease.exe"
LEASE="$(cygpath -w "$LEASE_EXE")"
LOAD="$(cygpath -w "$BIN/FakeLoad.exe")"
BASH_EXE="$(cygpath -w "$(command -v bash)")"
PASS=0
FAIL=0
FAILED=()
BROKER=""

log()	{ printf '%s\n' "$*" | tee -a "$RUN/report.txt"; }
pass()	{ PASS=$((PASS + 1)); log "  ok    $1"; }
fail()	{ FAIL=$((FAIL + 1)); FAILED+=("$SCENARIO: $1"); log "  FAIL  $1"; [ -n "${2:-}" ] && printf '%s\n' "$2" | sed 's/^/        | /' | tee -a "$RUN/report.txt"; }

# expect DESCRIPTION TEXT PATTERN (fixed string)
expect()	{ if printf '%s' "$2" | grep -qF -- "$3"; then pass "$1"; else fail "$1 (missing: $3)" "$2"; fi; }
expect_not()	{ if printf '%s' "$2" | grep -qF -- "$3"; then fail "$1 (unexpected: $3)" "$2"; else pass "$1"; fi; }
expect_code()	{ if [ "$2" = "$3" ]; then pass "$1"; else fail "$1 (exit $2, wanted $3)" "${OUT:-}"; fi; }

# Broker

start_broker()
{
	local config="${1:-$ROOT/tests/integration/config.json}"
	cp "$config" "$RUN/config.json"
	"$BIN/AgentResourceBroker.exe" --pipe "$AGENT_BROKER_PIPE" --state "$(cygpath -w "$RUN/state.json")" \
		--config "$(cygpath -w "$RUN/config.json")" --no-dialog --test >> "$RUN/broker.log" 2>&1 &
	BROKER=$!
	for _ in $(seq 1 100); do
		"$LEASE_EXE" status > /dev/null 2>&1 && return 0
		sleep 0.1
	done
	log "broker didn't start"; cat "$RUN/broker.log"; exit 1
}

stop_broker()
{
	[ -n "$BROKER" ] && kill "$BROKER" 2> /dev/null
	wait "$BROKER" 2> /dev/null
	BROKER=""
}

status()	{ "$LEASE_EXE" status 2>&1; }
owner()		{ "$LEASE_EXE" owner "$@" 2>&1; }
notices()	{ grep -F "owner notice:" "$RUN/broker.log"; }

# wait_for SECONDS PATTERN: until `status` shows PATTERN
wait_for()
{
	local end=$((SECONDS + $1))
	while [ $SECONDS -lt $end ]; do
		status | grep -qF -- "$2" && return 0
		sleep 0.3
	done
	return 1
}

wait_log()
{
	local end=$((SECONDS + $1))
	while [ $SECONDS -lt $end ]; do
		grep -qF -- "$2" "$RUN/broker.log" && return 0
		sleep 0.3
	done
	return 1
}

# Sessions

# session NAME [EXE] [detached]: a fake agent session (EXE claude.exe), or with "detached" a shell with no session
# above it (its launcher exits, breaking the parent chain).
session()
{
	local name=$1 exe=${2:-claude.exe} mode=${3:-}
	local dir="$RUN/$name"
	mkdir -p "$dir"
	cp "$BIN/FakeLoad.exe" "$dir/$exe"
	echo 0 > "$dir/n"
	if [ "$mode" = detached ]; then
		"$dir/$exe" --detach --serve "$(cygpath -w "$dir")"
	else
		"$dir/$exe" --serve "$(cygpath -w "$dir")" &
	fi
}

# in NAME COMMANDLINE: run a Windows command line in the session; sets OUT and CODE. A leading & starts it in the
# background and sets PID instead (its output: bg_out NAME N).
ses()
{
	local name=$1 line=$2 dir="$RUN/$1"
	local n=$(( $(cat "$dir/n") + 1 ))
	echo $n > "$dir/n"
	printf '%s' "$line" > "$dir/cmd-$n.tmp"
	mv "$dir/cmd-$n.tmp" "$dir/cmd-$n.txt"
	LAST=$n
	[ "$line" = exit ] && return 0
	local end=$((SECONDS + 180))
	while [ ! -f "$dir/code-$n.txt" ]; do
		[ $SECONDS -ge $end ] && { OUT="(timed out)"; CODE=124; return; }
		sleep 0.05
	done
	CODE=$(cat "$dir/code-$n.txt")
	OUT=$(cat "$dir/out-$n.txt" 2> /dev/null)
	PID=$(cat "$dir/pid-$n.txt" 2> /dev/null)
}

lease()		{ local name=$1; shift; ses "$name" "\"$LEASE\" $*"; }
work()		{ local name=$1; shift; ses "$name" "&\"$LOAD\" $*"; }
bg_lease()	{ local name=$1; shift; ses "$name" "&\"$LEASE\" $*"; }
bg_out()	{ cat "$RUN/$1/out-$2.txt" 2> /dev/null; }
quit()		{ ses "$1" exit; }
lease_id()	{ printf '%s' "$1" | sed -n 's/.*lease \([0-9][0-9]*\).*/\1/p' | head -1; }
alive()		{ tasklist //FI "PID eq $1" //NH 2> /dev/null | grep -q " $1 "; }

# Unowned load: a detached FakeLoad, no session above it
unowned()	{ "$BIN/FakeLoad.exe" --detach "$@"; }

ACQ="--gpu 0 --vram 0"

# Scenarios

scenario_basics()	# step 1 and acceptance 1, 4, 8
{
	session s1
	lease s1 acquire --name proj/main/build --req b1 --ram 40M --cpu 1 $ACQ --for 10m --what=core-build
	expect "acquire is granted" "$OUT" "granted   lease"
	expect_not "the session is found above the command" "$OUT" "No Claude Code process found"
	local id=$(lease_id "$OUT")
	lease s1 acquire --name proj/main/build --req b1 --ram 40M --cpu 1 $ACQ --for 10m
	expect "the same request ID repeats the answer" "$OUT" "(repeat)"
	lease s1 acquire --name proj/main/build --req b2 --ram 40M --cpu 1 $ACQ --for 10m
	expect "a new request after a compaction: exists, this session" "$OUT" "holder: this session"
	expect_code "exists exits 2" "$CODE" 2
	lease s1 reclaim --name proj/main/build --lease $id
	expect "re-claim from the same session" "$OUT" "re-claimed"
	expect_not "re-claim is not an adoption" "$OUT" "adopted"
	lease s1 acquire --name proj/main/test --ram 10M --cpu 1 --gpu 0 --for 1m
	expect "a missing VRAM estimate is refused" "$OUT" "say your VRAM (--vram) estimate, 0 if none"
	ses s1 "\"$BASH_EXE\" -c \"'$(cygpath -u "$LEASE")' mine --project proj\""
	expect "from Git Bash under the session: holder found" "$OUT" "holder: this session"
	lease s1 release --lease $id
	expect "release" "$OUT" "released  lease $id"
	lease s1 reclaim --name proj/main/build --lease $id
	expect "re-claim after release: gone" "$OUT" "gone      lease $id ended"
	quit s1

	session sh shell.exe detached
	sleep 0.5
	lease sh acquire --name owner/main/x --ram 10M --cpu 1 $ACQ --for 1m
	expect "no session above a detached shell" "$OUT" "No Claude Code process found"
	quit sh
}

scenario_liveness()	# step 2 and acceptance 2, 3
{
	session s2
	lease s2 acquire --name live/main/long --ram 30M --cpu 1 $ACQ --for 1h
	local id=$(lease_id "$OUT")
	work s2 --mb 25 --seconds 25
	wait_for 5 "work running" && pass "work under the session is seen" || fail "work under the session is seen" "$(status)"
	sleep 18
	local s=$(status)
	expect "long work, idle agent: still held, no stale" "$s" "live/main/long"
	if notices | grep -qF "live/main/long"; then fail "no owner notice during a long wait" "$(notices)"; else pass "no owner notice during a long wait"; fi
	wait_for 15 "work ended" && pass "the end of the work is seen" || fail "the end of the work is seen" "$(status)"
	lease s2 release --lease $id
	expect "released after the work" "$OUT" "released"

	# Overrun: stated 5s, runs 15s
	lease s2 acquire --name live/main/over --ram 30M --cpu 1 $ACQ --for 5s
	id=$(lease_id "$OUT")
	work s2 --mb 20 --seconds 15
	sleep 6
	lease s2 status
	expect "past its time: a note in the agent's next reply" "$OUT" "is past its stated time"
	wait_log 10 "live/main/over (lease $id) is" && pass "past its time + 4s: owner notice" || fail "owner notice on overrun" "$(notices)"
	expect "overrun: nothing stopped" "$(status)" "live/main/over"
	sleep 10
	lease s2 release --lease $id

	# Unresponsive: work ends, no release
	lease s2 acquire --name live/main/quiet --ram 30M --cpu 1 $ACQ --for 1m
	id=$(lease_id "$OUT")
	work s2 --mb 10 --seconds 3
	wait_log 20 "lease $id live/main/quiet: active -> ended (its work ended, no release followed)" && pass "work ended, no release: freed after the grace" || fail "unresponsive agent freed" "$(tail -20 "$RUN/broker.log")"
	wait_log 2 "live/main/quiet (lease $id) didn't release" && pass "unresponsive: owner notice" || fail "unresponsive owner notice"

	# Never started
	lease s2 acquire --name live/main/never --ram 30M --cpu 1 $ACQ --for 1m
	id=$(lease_id "$OUT")
	wait_log 25 "lease $id live/main/never: active -> ended (no work started under it)" && pass "never started: freed after the grace" || fail "never started" "$(tail -5 "$RUN/broker.log")"

	# Over claim
	lease s2 acquire --name live/main/greedy --ram 10M --cpu 1 $ACQ --for 1m
	id=$(lease_id "$OUT")
	work s2 --mb 45 --seconds 6
	wait_log 10 "live/main/greedy (lease $id) uses" && pass "over its claim: owner notice" || fail "over-claim notice" "$(notices)"
	sleep 6
	lease s2 release --lease $id

	# Suspended and hung (no CPU, no disk)
	lease s2 acquire --name live/main/frozen --ram 30M --cpu 1 $ACQ --for 1m
	id=$(lease_id "$OUT")
	work s2 --mb 10 --seconds 30
	wait_for 5 "work running" > /dev/null
	owner suspend $id on > /dev/null
	wait_for 5 "suspended" && pass "owner suspend: shown as suspended" || fail "suspended shown" "$(status)"
	owner suspend $id off > /dev/null
	wait_for 12 "no progress for" && pass "no CPU or disk for a while: no progress shown" || fail "hung work shown" "$(status)"
	owner end $id > /dev/null
	lease s2 release --lease $id
	quit s2

	# Renewal fallback without a session
	session sh2 shell.exe detached
	sleep 0.5
	lease sh2 acquire --name owner/main/renew --ram 10M --cpu 1 $ACQ --for 1m
	id=$(lease_id "$OUT")
	sleep 6
	lease sh2 renew --lease $id
	expect "renew" "$OUT" "renewed"
	sleep 6
	expect "renewed in time: still held" "$(status)" "owner/main/renew"
	wait_log 12 "lease $id owner/main/renew: active -> ended (stale: no renewal)" && pass "no renewals: stale" || fail "stale after missed renewals"
	quit sh2
}

scenario_orphans()	# acceptance 5 and 6
{
	session s3
	lease s3 acquire --name orph/main --ram 30M --cpu 1 $ACQ --for 10m
	local id=$(lease_id "$OUT")
	work s3 --mb 30 --seconds 40
	local workPid=$PID
	lease s3 acquire --name orph/main/helper --ram 20M --cpu 1 $ACQ --for 10m
	local helper=$(lease_id "$OUT")
	work s3 --mb 25 --seconds 40
	wait_for 5 "orph/main/helper" > /dev/null
	sleep 2
	quit s3
	wait_for 4 "orphaned" && pass "session killed: orphaned within a few samples" || fail "orphaned" "$(status)"
	wait_log 3 "orph/main (lease $id): its agent is gone" && pass "orphaned: owner notice" || fail "orphan notice" "$(notices)"
	alive $workPid && pass "work keeps running after its session dies (Windows doesn't end it)" || fail "work survived its session"

	session s3b
	lease s3b mine --project orph
	expect "a restarted session sees the gone holder" "$OUT" "holder gone"
	expect "and the adopt command" "$OUT" "adopt: AgentLease reclaim --name orph/main --lease $id"
	lease s3b reclaim --name orph/main --lease $id
	expect "the restarted session adopts it" "$OUT" "(adopted)"
	sleep 2
	expect "adopted: active again" "$(lease s3b mine --project orph; echo "$OUT")" "holder: this session"

	# The helper's parent died and nobody adopts it: freed after the window
	wait_log 15 "lease $helper orph/main/helper: orphaned -> ended (not adopted in time)" && pass "helper of a dead parent, not adopted: freed" || fail "helper freed" "$(tail -8 "$RUN/broker.log")"
	sleep 1
	unowned --mb 1 --seconds 1
	lease s3b acquire --name orph/main/big --ram 300M --cpu 1 $ACQ --for 1m
	expect "its program now shows as nobody's" "$OUT" "no agent owns it"
	lease s3b release --lease $id
	quit s3b
}

scenario_budget()	# step 3
{
	session s4
	unowned --mb 50 --seconds 60
	unowned --mb 50 --seconds 60
	unowned --mb 50 --seconds 60
	sleep 2
	lease s4 acquire --name bud/main/a --ram 40M --cpu 1 $ACQ --for 1m
	expect "medium fits" "$OUT" "(medium: 100 MB stays free)"
	local a=$(lease_id "$OUT")
	lease s4 acquire --name bud/main2/b --ram 120M --cpu 1 $ACQ --for 1m
	expect "big refused: reserve held before use" "$OUT" "big task: needs 120 MB and 150 MB must stay free"
	expect "culprits: the lease" "$OUT" "bud/main/a lease $a"
	expect "culprits: unowned programs" "$OUT" "no agent owns it"
	expect "refusal offers to wait" "$OUT" "add --wait"
	expect_code "refused exits 1" "$CODE" 1
	lease s4 acquire --name bud/main2/c --ram 10M --cpu 1 $ACQ --for 1m
	expect "small still fits" "$OUT" "(small: 50 MB stays free)"
	local c=$(lease_id "$OUT")
	# --cpu 0.5: with a and c holding a core each, a whole core would need the pretend machine's CPU at exactly 0 (flaky)
	lease s4 acquire --name bud/main3/gpu --ram 10M --cpu 0.5 --gpu 10 --vram 30M --for 1m
	expect "GPU work is big" "$OUT" "big: 150 MB stays free"
	local g=$(lease_id "$OUT")
	lease s4 release --lease $a
	lease s4 release --lease $c
	lease s4 release --lease $g

	unowned --cpu 1 --seconds 15
	sleep 3
	lease s4 acquire --name bud/main/cpu --ram 10M --cpu 3 $ACQ --for 1m
	expect "CPU budget: busy core refuses a 3-core task" "$OUT" "needs 3 cores CPU and 1 core must stay free"
	sleep 13

	# History raises the reserve
	for i in 1 2 3; do
		lease s4 acquire --name hist/main/build --ram 10M --cpu 1 $ACQ --for 1m
		local h=$(lease_id "$OUT")
		ses s4 "\"$LEASE\" run --lease $h -- \"$LOAD\" --mb 45 --seconds 3"
		lease s4 release --lease $h
	done
	lease s4 acquire --name hist/main2/build --ram 10M --cpu 1 $ACQ --for 1m
	expect "after 3 runs near 45 MB, a 10 MB estimate is raised" "$OUT" "Held: "
	lease s4 release --lease $(lease_id "$OUT")
	quit s4
	sleep 2
}

scenario_jobs()	# AgentLease run, detached children
{
	session s5
	lease s5 acquire --name job/main/run --ram 40M --cpu 1 $ACQ --for 1m
	local id=$(lease_id "$OUT")
	ses s5 "\"$LEASE\" run --lease $id -- \"$LOAD\" --mb 5 --seconds 2"
	expect_code "run returns the command's exit code" "$CODE" 0
	ses s5 "\"$LEASE\" run --lease $id -- \"$BASH_EXE\" -c \"exit 7\""
	expect_code "run returns a failing command's code" "$CODE" 7
	bg_lease s5 run --lease $id -- "\"$LOAD\"" --mb 10 --detach --seconds 20
	sleep 4
	expect "a detached child stays in the lease's job" "$(status)" "job/main/run"
	expect "and its work is seen" "$(status)" "work running (1 process"
	# Without run, a detached child is tracked only if a sample saw it start under its launcher; that depends on timing,
	# so it isn't checked here (the orphan and budget scenarios cover programs nobody owns).
	lease s5 acquire --name job/main/tree --ram 10M --cpu 1 $ACQ --for 1m
	local tree=$(lease_id "$OUT")
	ses s5 "\"$LEASE\" run --lease 999 -- \"$LOAD\" --seconds 1"
	expect "run on a lease that doesn't exist" "$OUT" "there is no lease 999"
	owner end $id > /dev/null
	lease s5 release --lease $id
	lease s5 release --lease $tree
	quit s5
	sleep 4
}

scenario_game()	# step 4
{
	session s6
	cp "$BIN/FakeLoad.exe" "$RUN/FakeGame-Win64-Shipping.exe"
	cp "$BIN/FakeLoad.exe" "$RUN/FakeGame-helper.exe"
	"$RUN/FakeGame-helper.exe" --detach --mb 5 --seconds 6
	sleep 2
	expect_not "an exception doesn't start game mode" "$(status)" "game      "
	"$RUN/FakeGame-Win64-Shipping.exe" --detach --mb 40 --seconds 8
	wait_for 4 "the owner is playing FakeGame" && pass "a watch-list game starts game mode" || fail "game mode on" "$(status)"
	lease s6 acquire --name game/main/a --ram 40M --cpu 1 $ACQ --for 1m
	expect "RAM-heavy work waits" "$OUT" "the owner is playing FakeGame (since"
	lease s6 acquire --name game/main/b --ram 10M --cpu 2 $ACQ --for 1m
	expect "CPU-only work runs (the game doesn't need CPU)" "$OUT" "granted"
	lease s6 release --lease $(lease_id "$OUT")
	lease s6 acquire --name game/main/c --ram 10M --cpu 1 --gpu 5 --vram 10M --for 1m
	expect "GPU work waits" "$OUT" "GPU and VRAM"
	# Ask until the answer changes: "since" while it runs, "game mode ends" in the linger, then granted.
	local lingered=no end=$((SECONDS + 30))
	while [ $SECONDS -lt $end ]; do
		lease s6 acquire --name game/main/a --ram 40M --cpu 1 $ACQ --for 1m
		printf '%s' "$OUT" | grep -qF "game mode ends" && lingered=yes
		printf '%s' "$OUT" | grep -q "^granted" && break
		sleep 0.5
	done
	[ $lingered = yes ] && pass "just after the game closes: still waiting" || fail "just after the game closes: still waiting"
	expect "after the linger: granted" "$OUT" "granted"
	local id=$(lease_id "$OUT")

	# The agent's own game run is not game mode
	local before=$(grep -c "game mode on" "$RUN/broker.log")
	ses s6 "&\"$LEASE\" run --lease $id -- \"$(cygpath -w "$RUN/FakeGame-Win64-Shipping.exe")\" --mb 20 --seconds 5"
	sleep 3
	expect "the game runs under the lease" "$(status)" "work running"
	expect_not "a game started under a lease is not game mode" "$(status)" "game      "
	[ "$(grep -c "game mode on" "$RUN/broker.log")" = "$before" ] && pass "no game mode while it ran" || fail "game mode came on for the agent's own game run"
	sleep 3
	lease s6 release --lease $id

	owner game on > /dev/null
	lease s6 acquire --name game/main/d --ram 40M --cpu 1 $ACQ --for 1m
	expect "manual game mode refuses" "$OUT" "the owner switched game mode on"
	owner game off > /dev/null
	lease s6 acquire --name game/main/d --ram 40M --cpu 1 $ACQ --for 1m
	expect "manual off: granted" "$OUT" "granted"
	lease s6 release --lease $(lease_id "$OUT")
	quit s6
}

scenario_queue()	# step 5 and acceptance 9
{
	session s7
	session s8
	owner game on > /dev/null
	bg_lease s7 acquire --name q/main/a --ram 40M --cpu 1 $ACQ --for 1m --wait
	local waiter=$LAST
	sleep 1.5
	expect "a waiter is told its place" "$(bg_out s7 $waiter)" "Place 1; this returns when it's your turn."
	expect "the queue shows in status" "$(status)" "1. q/main/a"
	owner game off > /dev/null
	sleep 2.5
	expect "it's called back when its turn comes" "$(bg_out s7 $waiter)" "after waiting"
	lease s7 release --lease $(lease_id "$(bg_out s7 $waiter | tail -1)")

	# A waiter that goes away leaves the queue
	owner game on > /dev/null
	"$LEASE_EXE" acquire --name q/main/gone --ram 40M --cpu 1 $ACQ --for 1m --wait > "$RUN/gone.txt" 2>&1 &
	local gonePid=$!
	sleep 1.5
	kill $gonePid 2> /dev/null
	sleep 2.5
	expect_not "a waiter that went away left the queue" "$(status)" "q/main/gone"

	# The owner lets one through
	bg_lease s7 acquire --name q/main/b --ram 40M --cpu 1 $ACQ --for 1m --wait
	local b=$LAST
	sleep 1.5
	local ticket=$(status | sed -n 's/.*q\/main\/b (ticket \([0-9]*\)).*/\1/p')
	owner grant "$ticket" > /dev/null
	sleep 1.5
	expect "the owner lets one through game mode" "$(bg_out s7 $b)" "let through by the owner"
	owner game off > /dev/null
	lease s7 release --lease $(lease_id "$(bg_out s7 $b | tail -1)")

	# Family limits: one session's helpers vs another session
	lease s7 acquire --name fam/main/h1 --ram 10M --cpu 1 $ACQ --for 1m
	local h1=$(lease_id "$OUT")
	lease s7 acquire --name fam/main/h2 --ram 10M --cpu 1 $ACQ --for 1m
	local h2=$(lease_id "$OUT")
	lease s7 acquire --name fam/main/h3 --ram 10M --cpu 1 $ACQ --for 1m
	expect "a third helper in one family is refused" "$OUT" "fam/main already holds 2 leases"
	lease s8 acquire --name other/main --ram 10M --cpu 1 $ACQ --for 1m
	expect "another session is not held up by it" "$OUT" "granted"
	local o=$(lease_id "$OUT")
	bg_lease s7 acquire --name fam/main/h3 --ram 10M --cpu 1 $ACQ --for 1m --wait
	local h3=$LAST
	sleep 1.5
	lease s7 release --lease $h1
	sleep 2.5
	expect "the waiting helper gets the freed family slot" "$(bg_out s7 $h3)" "granted"
	lease s7 release --lease $h2
	lease s7 release --lease $(lease_id "$(bg_out s7 $h3 | tail -1)")
	lease s8 release --lease $o
	quit s7
	quit s8
}

scenario_races()	# acceptance 7
{
	local granted=0 bad=0
	for i in $(seq 1 50); do
		"$LEASE_EXE" acquire --name race/main/r$i --req a$i --ram 10M --cpu 1 $ACQ --for 1m > "$RUN/race-a.txt" 2>&1 &
		local p1=$!
		"$LEASE_EXE" acquire --name race/main/r$i --req b$i --ram 10M --cpu 1 $ACQ --for 1m > "$RUN/race-b.txt" 2>&1 &
		local p2=$!
		wait $p1 $p2
		local g=$(cat "$RUN/race-a.txt" "$RUN/race-b.txt" | grep -c "^granted")
		local e=$(cat "$RUN/race-a.txt" "$RUN/race-b.txt" | grep -c "^exists")
		if [ "$g" = 1 ] && [ "$e" = 1 ]; then granted=$((granted + 1)); else bad=$((bad + 1)); cat "$RUN/race-a.txt" "$RUN/race-b.txt" >> "$RUN/race-bad.txt"; fi
		local id=$(lease_id "$(cat "$RUN/race-a.txt" "$RUN/race-b.txt" | grep "^granted")")
		"$LEASE_EXE" release --lease $id > /dev/null 2>&1
	done
	[ $bad = 0 ] && pass "50 races on one name: exactly one grant each time" || fail "races: $bad of 50 went wrong" "$(head -20 "$RUN/race-bad.txt")"

	session r1
	session r2
	lease r1 acquire --name race/main --ram 10M --cpu 1 $ACQ --for 1m
	local id=$(lease_id "$OUT")
	lease r2 acquire --name race/main --ram 10M --cpu 1 $ACQ --for 1m
	expect "two live sessions, one name: the second is told to pick another" "$OUT" "pick another name"
	lease r2 reclaim --name race/main --lease $id
	expect "and can't re-claim it" "$OUT" "belongs to another live session"
	lease r2 release --lease $id
	expect "or release it" "$OUT" "belongs to another live session"
	lease r1 release --lease $id
	quit r1
	quit r2
}

scenario_restart()	# acceptance 10
{
	session s9
	lease s9 acquire --name rs/main/job --ram 40M --cpu 1 $ACQ --for 10m
	local job=$(lease_id "$OUT")
	bg_lease s9 run --lease $job -- "\"$LOAD\"" --mb 20 --seconds 25
	lease s9 acquire --name rs/main/tree --ram 20M --cpu 1 $ACQ --for 10m
	local tree=$(lease_id "$OUT")
	work s9 --mb 20 --seconds 25
	sleep 3
	stop_broker
	sleep 2
	start_broker
	sleep 2
	local s=$(status)
	expect "after a restart the run lease is back" "$s" "rs/main/job"
	expect "after a restart the tree lease is back" "$s" "rs/main/tree"
	lease s9 mine --project rs
	expect "its holder is still this session" "$OUT" "holder: this session"
	expect "its work is found again" "$OUT" "work running"
	lease s9 acquire --name rs/other/x --ram 10M --cpu 1 $ACQ --for 1m
	expect "IDs keep growing after a restart" "$OUT" "lease $((tree + 1))"
	lease s9 release --lease $((tree + 1))
	owner end $job > /dev/null
	lease s9 release --lease $job
	lease s9 release --lease $tree
	quit s9
	sleep 20
}

scenario_compose()	# Docker by --compose
{
	if ! docker version > /dev/null 2>&1 || ! docker image inspect ubuntu:24.04 > /dev/null 2>&1; then
		log "  skip  compose (Docker or the ubuntu:24.04 image isn't here)"
		return
	fi
	local file="$RUN/compose.yml"
	printf 'services:\n  sleeper:\n    image: ubuntu:24.04\n    command: ["sleep", "40"]\n    mem_limit: 20m\n' > "$file"
	session s10
	lease s10 acquire --name stack/main/tests --ram 20M --cpu 1 $ACQ --for 5m --compose brokertest
	local id=$(lease_id "$OUT")
	expect "a stack is big" "$OUT" "(big:"
	docker compose -p brokertest -f "$file" up -d > "$RUN/compose.txt" 2>&1
	wait_for 10 "stack brokertest running" && pass "the stack is seen through Docker's events" || fail "stack seen" "$(status)"
	owner suspend $id on > /dev/null
	sleep 1
	[ "$(docker inspect -f '{{.State.Paused}}' brokertest-sleeper-1 2> /dev/null)" = true ] && pass "owner suspend pauses the stack through Docker" || fail "stack paused"
	sleep 12
	expect "a paused stack keeps its lease past the grace" "$(status)" "stack/main/tests"
	owner suspend $id off > /dev/null
	docker compose -p brokertest -f "$file" down -t 1 > /dev/null 2>&1
	wait_for 20 "work ended" && pass "the stack stopping ends the work" || fail "stack stopped seen" "$(status)"
	lease s10 release --lease $id
	quit s10
}

scenario_dialog()	# step 6: the window, filled, saved as PNGs (8 s after start, then the broker exits)
{
	stop_broker
	mkdir -p "$RUN/shots"
	"$BIN/AgentResourceBroker.exe" --pipe "$AGENT_BROKER_PIPE" --state "$(cygpath -w "$RUN/state.json")" \
		--config "$(cygpath -w "$RUN/config.json")" --test --screenshot "$(cygpath -w "$RUN/shots")" >> "$RUN/broker.log" 2>&1 &
	BROKER=$!
	for _ in $(seq 1 50); do "$LEASE_EXE" status > /dev/null 2>&1 && break; sleep 0.1; done
	session d1
	session d2
	lease d1 acquire --name dlg/main/build --ram 40M --cpu 1 $ACQ --for 10m --what=core-build
	work d1 --mb 30 --seconds 20
	lease d1 acquire --name dlg/main/probe --ram 10M --cpu 1 $ACQ --for 1m --what=probe
	lease d2 acquire --name dlg/other --ram 20M --cpu 1 $ACQ --for 10m --what=orphan-demo
	work d2 --mb 20 --seconds 20
	sleep 1.5
	quit d2
	owner game on > /dev/null
	bg_lease d1 acquire --name dlg/main2/wait --ram 40M --cpu 1 $ACQ --for 1m --wait
	wait "$BROKER"
	BROKER=""
	local count=$(ls "$RUN/shots"/*.png 2> /dev/null | wc -l)
	[ "$count" = 7 ] && pass "the dialog saved all 7 pages" || fail "dialog pages saved: $count"
	local saved=$(cat "$RUN/config.json")
	expect "a process added to the watch list from the dialog is saved" "$saved" '"patterns":["fakeload*"]'
	expect "a limit changed in the dialog is saved" "$saved" '"cpu":{"mediumFrom":2.5'
	quit d1
	start_broker
}

scenario_cost()	# the broker's own RAM and CPU
{
	local before=$(owner self)
	log "  info  $before"
	local mb=$(printf '%s' "$before" | sed -n 's/.*private \([0-9.]*\) MB.*/\1/p')
	awk "BEGIN { exit !($mb < 100) }" && pass "under 100 MB ($mb MB private)" || fail "memory $mb MB"
}

scenario_idle_cost()	# a real (not simulated) broker, idle for a minute with the default 3 s sample
{
	stop_broker
	printf '{"version":1}' > "$RUN/default-config.json"
	start_broker "$RUN/default-config.json"
	local start=$(owner self)
	sleep 60
	local end=$(owner self)
	log "  info  start: $start"
	log "  info  after a minute: $end"
	local s1=$(printf '%s' "$start" | sed -n 's/.*CPU \([0-9.]*\) s.*/\1/p')
	local s2=$(printf '%s' "$end" | sed -n 's/.*CPU \([0-9.]*\) s.*/\1/p')
	local pct=$(awk "BEGIN { printf \"%.3f\", ($s2 - $s1) / 60 * 100 }")
	awk "BEGIN { exit !($pct < 1) }" && pass "idle: $pct % of one core over a minute" || fail "idle CPU $pct %"
	local mb=$(printf '%s' "$end" | sed -n 's/.*private \([0-9.]*\) MB.*/\1/p')
	awk "BEGIN { exit !($mb < 100) }" && pass "idle: $mb MB private" || fail "idle memory $mb MB"
	stop_broker
	start_broker
}

# Run

ALL="basics liveness orphans budget jobs game queue races restart compose dialog cost idle_cost"
LIST="${*:-$ALL}"
log "run folder: $RUN"
start_broker
for SCENARIO in $LIST; do
	log "== $SCENARIO"
	"scenario_$SCENARIO"
done
stop_broker
log ""
log "$PASS passed, $FAIL failed"
for f in "${FAILED[@]}"; do log "  - $f"; done
[ $FAIL = 0 ]
