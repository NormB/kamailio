# Runtime test helpers for the vcon module in Kamailio.  Source it, then:
#     start_kamailio "<cfg body>"     module loads/params + routes
#     rpc <method> [json-params]      prints the JSON-RPC reply
#     stop_kamailio
# Kamailio is the one built in $KAMAILIO_BUILD (default: <tree>/build).
# Everything lives in a private work directory, removed on exit
# (KEEP_WORK=1 keeps it).

TOP=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BUILD=${KAMAILIO_BUILD:-$TOP/build}
BIN="$BUILD/src/kamailio"
MODS="$BUILD/src/modules"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/vcon-kam-e2e.XXXXXX")
PORT=${E2E_PORT:-27180}
UAS_PORT=$((PORT + 1))
UAC_PORT=$((PORT + 2))
HTTP_PORT=$((PORT + 3))
KAM_PID=
PASS=0
FAIL=0
ulimit -c 0

cleanup() {
	[ -n "$KAM_PID" ] && kill "$KAM_PID" 2>/dev/null
	pkill -f "[s]ipp.*-p $UAS_PORT" 2>/dev/null
	wait 2>/dev/null
	if [ -n "${KEEP_WORK:-}" ]; then echo "work dir kept: $WORK"; else rm -rf "$WORK"; fi
}
trap cleanup EXIT

pass() { echo "PASS: $1"; PASS=$((PASS+1)); }
fail() { echo "FAIL: $1"; FAIL=$((FAIL+1)); }
check() { # check <description> <command...>
	local d=$1; shift
	if "$@"; then pass "$d"; else fail "$d"; fi
}

finish() {
	echo
	echo "passed: $PASS  failed: $FAIL"
	[ "$FAIL" -eq 0 ]
	exit $?
}

# the module path of one module (cmake puts each in its own directory)
modpath() {
	if [ -f "$MODS/$1/$1.so" ]; then echo "$MODS/$1/$1.so"; else echo "$MODS/$1.so"; fi
}

# write_cfg <file> <body>; NO_XHTTP=1 leaves xhttp (and RPC) out
write_cfg() {
	local http=
	if [ -z "${NO_XHTTP:-}" ]; then
		http="listen=tcp:127.0.0.1:$HTTP_PORT
tcp_accept_no_cl=yes
http_reply_parse=yes
loadmodule \"$(modpath xhttp)\"
loadmodule \"$(modpath jsonrpcs)\"
modparam(\"jsonrpcs\", \"transport\", 1)"
	fi
	cat > "$1" <<CFG
#!KAMAILIO
debug=${E2E_DEBUG:-2}
log_stderror=yes
memdbg=5
memlog=5
children=${E2E_WORKERS:-4}
tcp_children=2
listen=udp:127.0.0.1:$PORT
$http

loadmodule "$(modpath kex)"
loadmodule "$(modpath corex)"
loadmodule "$(modpath counters)"
loadmodule "$(modpath tm)"
loadmodule "$(modpath sl)"
loadmodule "$(modpath rr)"
loadmodule "$(modpath pv)"
loadmodule "$(modpath xlog)"
loadmodule "$(modpath textops)"
loadmodule "$(modpath siputils)"
loadmodule "$(modpath cfgutils)"
loadmodule "$(modpath dialog)"
loadmodule "$(modpath vcon)"

$2
CFG
}

# start_refused <body> <message>: kamailio must refuse to start and log it
start_refused() {
	write_cfg "$WORK/refused.cfg" "$1"
	timeout 15 "$BIN" -DD -E -f "$WORK/refused.cfg" -m 64 -M 8 -w "$WORK" \
		-Y "$WORK" -P "$WORK/refused.pid" > "$WORK/refused.log" 2>&1
	local rc=$?
	[ $rc -ne 0 ] && [ $rc -ne 124 ] && grep -qF -- "$2" "$WORK/refused.log"
}

# cfg_check <body>: 0 when kamailio -c accepts the cfg (output in check.log)
cfg_check() {
	write_cfg "$WORK/check.cfg" "$1"
	"$BIN" -c -Y "$WORK" -f "$WORK/check.cfg" > "$WORK/check.log" 2>&1
}

# rpc <method> [json-params]: print the JSON-RPC reply
rpc() {
	curl -s --max-time 5 -H 'Content-Type: application/json' \
		--data "{\"jsonrpc\":\"2.0\",\"method\":\"$1\",\"params\":${2:-[]},\"id\":1}" \
		"http://127.0.0.1:$HTTP_PORT/RPC"
}

start_kamailio() {
	local cfg="$WORK/kamailio.cfg"
	write_cfg "$cfg" "$1"
	if ! "$BIN" -c -Y "$WORK" -f "$cfg" > "$WORK/check.log" 2>&1; then
		echo "cfg check failed:"; tail -15 "$WORK/check.log"
		return 1
	fi
	"$BIN" -DD -E -f "$cfg" -m 64 -M 8 -w "$WORK" -Y "$WORK" -P "$WORK/kamailio.pid" \
		>> "$WORK/kamailio.log" 2>&1 &
	KAM_PID=$!
	local i=0
	until rpc core.version 2>/dev/null | grep -q result; do
		kill -0 "$KAM_PID" 2>/dev/null || { echo "kamailio died:"; tail -20 "$WORK/kamailio.log"; return 1; }
		[ $i -ge 100 ] && { echo "kamailio did not start"; return 1; }
		sleep 0.1; i=$((i+1))
	done
	sleep 0.3
}

stop_kamailio() {
	[ -n "$KAM_PID" ] || return 0
	kill "$KAM_PID" 2>/dev/null
	wait "$KAM_PID" 2>/dev/null
	KAM_PID=
}

json_get() { # json_get '<json>' '<python expression on r>'
	python3 -I -c 'import json,sys; r=json.loads(sys.argv[1]); print(eval(sys.argv[2]))' "$1" "$2"
}

vstat() { # vstat <name>: value of the vcon <name> counter
	json_get "$(rpc cnt.get '["vcon","'"$1"'"]')" "r.get('result')"
}

log_clean() {
	! grep -E 'segfault|SIGSEGV|core dumped|signal 11|ALERT:' "$WORK/kamailio.log"
}

# uas <scenario.xml> <calls>: a SIPp UAS in the background
uas() {
	sipp -sf "$HERE/sipp/$1" -i 127.0.0.1 -p "$UAS_PORT" -m "$2" -bg \
		-trace_err -error_file "$WORK/uas-err.log" > /dev/null 2>&1
	sleep 0.3
}

# uac <ruri-user> [call-ms]: one call from test/sipp/uac.xml; 0 on success
uac() {
	timeout 30 sipp 127.0.0.1:"$PORT" -sf "$HERE/sipp/uac.xml" -s "$1" -i 127.0.0.1 -p "$UAC_PORT" \
		-m 1 -d "${2:-500}" -timeout 20 -timeout_error \
		-trace_err -error_file "$WORK/uac-err.log" > /dev/null 2>&1
}

# wait_vcon <n> [seconds]: wait until the spool holds n finished vCons
wait_vcon() {
	local i=0 max=$(( ${2:-5} * 10 ))
	while [ "$(ls "$WORK/spool"/*.vcon 2>/dev/null | wc -l)" -lt "$1" ]; do
		[ $i -ge $max ] && return 1
		sleep 0.1; i=$((i+1))
	done
}

# vcon_assert <file> <python expr on v>...: schema-valid core-05, strict
# members, and every expression true
vcon_assert() {
	python3 -I "$HERE/vcon_assert.py" "$@"
}
