#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# bonsai_bench.sh - Bonsai Tree Benchmark & Runtime Verification Script
#
# Controls test_bonsai_tree module via sysfs parameter triggers and debugfs,
# capturing dmesg telemetry and wrapping runs with perf stat hardware counters.

set -euo pipefail

SYSFS_PARAM_DIR="/sys/module/test_bonsai_tree/parameters"
DEBUGFS_BENCH_DIR="/sys/kernel/debug/dynamic_debug/bench"

PERF_EVENTS="cycles,instructions,L1-dcache-loads,L1-dcache-load-misses,LLC-loads,LLC-load-misses"

# Terminal color escapes
ESC=$'\033'
GREEN="${ESC}[0;32m"
YELLOW="${ESC}[0;33m"
RED="${ESC}[0;31m"
BLUE="${ESC}[0;34m"
NC="${ESC}[0;0m"

function log_info() {
	echo -e "${BLUE}[+]${NC} $*"
}

function log_pass() {
	echo -e "${GREEN}[PASS]${NC} $*"
}

function log_warn() {
	echo -e "${YELLOW}[WARN]${NC} $*"
}

function log_err() {
	echo -e "${RED}[ERR]${NC} $*"
}

function ensure_module() {
	if [ ! -d "$SYSFS_PARAM_DIR" ]; then
		log_info "Loading test_bonsai_tree module..."
		modprobe test_bonsai_tree do_stress=0 do_live=0 do_bench=0 || {
			log_err "Failed to modprobe test_bonsai_tree"
			exit 1
		}
	fi
}

function run_perf_wrapped() {
	local desc="$1"
	shift
	local cmd=("$@")

	echo
	log_info "Running: $desc"
	local mark
	mark=$(dmesg | wc -l)

	if command -v perf >/dev/null 2>&1; then
		perf stat -e "$PERF_EVENTS" -- "${cmd[@]}"
	else
		"${cmd[@]}"
	fi

	echo
	log_info "Kernel Telemetry (dmesg):"
	dmesg | tail -n +"$((mark + 1))" | grep "test_bonsai" || true
}

function trigger_live() {
	ensure_module
	run_perf_wrapped "Live Builtin & Extable Validation" \
		bash -c "echo 1 > $SYSFS_PARAM_DIR/do_live"
}

function trigger_stress() {
	local scale="${1:-16384}"
	ensure_module

	log_info "Configuring max_scale=$scale"
	echo "$scale" > "$SYSFS_PARAM_DIR/max_scale"

	run_perf_wrapped "Maple vs Bonsai Stress Equivalence (scale=$scale)" \
		bash -c "echo 1 > $SYSFS_PARAM_DIR/do_stress"
}

function trigger_bench() {
	local scale="${1:-16384}"
	local lookups="${2:-1000000}"
	ensure_module

	log_info "Configuring max_scale=$scale num_lookups=$lookups"
	echo "$scale" > "$SYSFS_PARAM_DIR/max_scale"
	echo "$lookups" > "$SYSFS_PARAM_DIR/num_lookups"

	run_perf_wrapped "Micro-Benchmark & Latency Telemetry (scale=$scale lookups=$lookups)" \
		bash -c "echo 1 > $SYSFS_PARAM_DIR/do_bench"
}

function trigger_debugfs() {
	local iters="${1:-100}"
	ensure_module

	if [ ! -d "$DEBUGFS_BENCH_DIR" ]; then
		log_warn "debugfs bench dir not present, mounting debugfs if needed..."
		mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
	fi

	if [ -f "$DEBUGFS_BENCH_DIR/bench_all" ]; then
		run_perf_wrapped "Debugfs Clone, Repot & Maple Bridge ($iters iters)" \
			bash -c "echo $iters > $DEBUGFS_BENCH_DIR/bench_all"
	elif [ -f "$DEBUGFS_BENCH_DIR/clone_bt" ]; then
		run_perf_wrapped "Debugfs Clone Bonsai ($iters iters)" \
			bash -c "echo $iters > $DEBUGFS_BENCH_DIR/clone_bt"
	else
		log_err "Debugfs benchmark entries not found at $DEBUGFS_BENCH_DIR"
	fi
}

function run_all() {
	log_info "=== Starting Full Bonsai Verification & Benchmark ==="
	trigger_live
	trigger_stress 4000
	trigger_bench 4000 500000
	trigger_debugfs 100
	log_pass "Full run complete."
}

function usage() {
	echo "Usage: $0 <command> [args]"
	echo
	echo "Commands:"
	echo "  live                      Run live builtin & extable validation"
	echo "  stress [\"\$scale\"]          Run stress equivalence (default: 16384)"
	echo "  bench [\"\$scale\"] [\"\$n\"]    Run micro-benchmark (default: 16384 1000000)"
	echo "  debugfs [\"\$iters\"]        Run debugfs clone/repot bench (default: 100)"
	echo "  all                       Run full test and benchmark workflow"
	echo "  load                      Load module with zero initial tests"
	echo "  unload                    Unload test_bonsai_tree module"
	echo
	exit 1
}

case "${1:-usage}" in
	live)
		trigger_live
		;;
	stress)
		trigger_stress "${2:-16384}"
		;;
	bench)
		trigger_bench "${2:-16384}" "${3:-1000000}"
		;;
	debugfs)
		trigger_debugfs "${2:-100}"
		;;
	all)
		run_all
		;;
	load)
		ensure_module
		log_pass "Module loaded and ready."
		;;
	unload)
		rmmod test_bonsai_tree 2>/dev/null && log_pass "Module unloaded." || log_warn "Module not loaded."
		;;
	*)
		usage
		;;
esac
