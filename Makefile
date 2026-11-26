# VitalWatch - host cross-build for QNX 8.0 (x86_64, QEMU target)
#
# Usage (from the SDP environment):
#   source ~/qnx/qnx800/qnxsdp-env.sh
#   make            # builds build/x86_64/{vitalsd,sensor_sim,alarmd}
#   make clean

QCC     ?= qcc
VARIANT ?= gcc_ntox86_64
CFLAGS  ?= -V$(VARIANT) -Wall -Wextra -O2 -Iinclude
LDFLAGS ?= -V$(VARIANT)

BUILD := build/x86_64

all: $(BUILD)/vitalsd $(BUILD)/sensor_sim $(BUILD)/alarmd

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/vitalsd: src/vitalsd.c include/vitals.h | $(BUILD)
	$(QCC) $(CFLAGS) -o $@ src/vitalsd.c $(LDFLAGS)

$(BUILD)/sensor_sim: src/sensor_sim.c include/vitals.h | $(BUILD)
	$(QCC) $(CFLAGS) -o $@ src/sensor_sim.c $(LDFLAGS) -lm

$(BUILD)/alarmd: src/alarmd.c include/vitals.h | $(BUILD)
	$(QCC) $(CFLAGS) -o $@ src/alarmd.c $(LDFLAGS)

clean:
	rm -rf build

.PHONY: all clean
