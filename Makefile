# VitalWatch - host cross-build for QNX 8.0 (x86_64, QEMU target)
#
# Usage (from the SDP environment):
#   source ~/qnx/qnx800/qnxsdp-env.sh
#   make            # builds build/x86_64/vitalsd and build/x86_64/sensor_sim
#   make clean

QCC     ?= qcc
VARIANT ?= gcc_ntox86_64
CFLAGS  ?= -V$(VARIANT) -Wall -Wextra -O2 -Iinclude
LDFLAGS ?= -V$(VARIANT)

BUILD := build/x86_64

all: $(BUILD)/vitalsd $(BUILD)/sensor_sim

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/vitalsd: src/vitalsd.c include/vitals.h | $(BUILD)
	$(QCC) $(CFLAGS) -o $@ src/vitalsd.c $(LDFLAGS)

$(BUILD)/sensor_sim: src/sensor_sim.c include/vitals.h | $(BUILD)
	$(QCC) $(CFLAGS) -o $@ src/sensor_sim.c $(LDFLAGS) -lm

clean:
	rm -rf build

.PHONY: all clean
