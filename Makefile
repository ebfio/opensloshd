# opensloshd — host build (mock backend) and test suite.
#
# The ARMv7 target build lives in packaging/build-armv7.sh (Docker, gcc-arm-
# linux-gnueabihf + libsystemd:armhf). Host builds never compile the sd-bus
# backend.

CC      ?= cc
CFLAGS  := -std=c11 -O2 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L \
           -Isrc
BUILD   := build/host

CORE_SRC := src/policy.c src/config.c
MOCK_SRC := src/backend_mock.c src/executor.c
HDRS     := src/policy.h src/config.h src/backend.h src/backend_mock.h \
            src/executor.h src/async_status.h

.PHONY: all test clean

all: $(BUILD)/test_unit $(BUILD)/test_scenarios $(BUILD)/opensloshd-mock

$(BUILD)/test_unit: tests/test_unit.c $(CORE_SRC) $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_unit.c $(CORE_SRC)

$(BUILD)/test_scenarios: tests/test_scenarios.c tests/harness.c \
                         $(CORE_SRC) $(MOCK_SRC) $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_scenarios.c tests/harness.c \
	    $(CORE_SRC) $(MOCK_SRC)

$(BUILD)/opensloshd-mock: src/main.c $(CORE_SRC) $(MOCK_SRC) $(HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ src/main.c $(CORE_SRC) $(MOCK_SRC)

test: all
	$(BUILD)/test_unit
	$(BUILD)/test_scenarios

clean:
	rm -rf $(BUILD)
