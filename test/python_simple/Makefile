# PInsight Python Tracing Test
#
# Usage:
#   make trace PINSIGHT_BUILD_DIR=<path_to_build_dir>
#
# Requires: LTTng userspace session daemon (lttng-sessiond -d)

PINSIGHT_BUILD_DIR ?= ../../build
SESSION := python-simple-trace

.PHONY: trace clean

trace:
	@echo "=== PInsight Python Tracing Test ==="
	@echo "Creating LTTng session..."
	lttng create $(SESSION)
	lttng enable-event -s $(SESSION) --userspace "pysysmon_pinsight_lttng_ust:*"
	lttng start $(SESSION)
	LD_PRELOAD=$(PINSIGHT_BUILD_DIR)/libpinsight.so \
	  PYTHONPATH=$(PINSIGHT_BUILD_DIR) \
	  python3 -m pinsight python_simple.py
	lttng stop $(SESSION)
	@echo ""
	@echo "=== Trace Output ==="
	lttng view $(SESSION) | head -50
	lttng destroy $(SESSION)

clean:
	lttng destroy $(SESSION) 2>/dev/null || true
