CC ?= cc
PYTHON ?= python3
CROSS ?= arm-none-eabi-
CFLAGS_HOST = -std=c11 -O2 -Wall -Wextra -Werror -Isrc -Ifirmware
CFLAGS_ARM = -std=c11 -Os -g3 -Wall -Wextra -Werror -Isrc -Ifirmware -mcpu=cortex-m7 -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard -ffreestanding -fno-builtin -ffunction-sections -fdata-sections -fno-common -fno-strict-aliasing
ARM_OBJECTS = build/arm/tx_dsp.o build/arm/tx_interpolation.o build/arm/adapter.o build/arm/runtime.o

.PHONY: all test test-arm clean payload
all: test

build:
	mkdir -p build

test: | build
	$(CC) $(CFLAGS_HOST) src/tx_dsp.c tests/test_tx_dsp.c -lm -o build/test_tx_dsp
	./build/test_tx_dsp
	$(CC) $(CFLAGS_HOST) src/tx_dsp.c src/tx_protocol.c tests/test_protocol.c -lm -o build/test_protocol
	./build/test_protocol
	$(CC) $(CFLAGS_HOST) firmware/tx_interpolation.c tests/test_tx_interpolation.c -lm -o build/test_tx_interpolation
	./build/test_tx_interpolation
	$(CC) $(CFLAGS_HOST) src/tx_dsp.c firmware/tx_interpolation.c firmware/adapter.c tests/test_adapter.c -lm -pthread -o build/test_adapter
	./build/test_adapter
	$(PYTHON) -m unittest discover -s tests -p 'test_*.py'

build/arm:
	mkdir -p build/arm

build/arm/tx_dsp.o: src/tx_dsp.c src/tx_dsp.h src/tx_math.h | build/arm
	$(CROSS)gcc $(CFLAGS_ARM) -c $< -o $@
build/arm/tx_interpolation.o: firmware/tx_interpolation.c firmware/tx_interpolation.h | build/arm
	$(CROSS)gcc $(CFLAGS_ARM) -c $< -o $@
build/arm/adapter.o: firmware/adapter.c firmware/adapter.h firmware/tx_interpolation.h src/tx_dsp.h | build/arm
	$(CROSS)gcc $(CFLAGS_ARM) -c $< -o $@
build/arm/runtime.o: firmware/runtime.c | build/arm
	$(CROSS)gcc $(CFLAGS_ARM) -c $< -o $@

build/tx-port.o: $(ARM_OBJECTS)
	$(CROSS)gcc $(CFLAGS_ARM) -r -nostdlib $(ARM_OBJECTS) -o $@
	$(PYTHON) -c 'import subprocess, sys; symbols = subprocess.check_output([sys.argv[1], "-u", sys.argv[2]], text=True); assert "__atomic_" not in symbols and "__sync_" not in symbols, symbols' $(CROSS)nm $@

payload: build/tx-port.o
	$(CROSS)size $<
	@echo 'Relocatable Cortex-M7 analysis object only: no target placement, hooks or installable firmware.'

# These artifacts use arbitrary emulator addresses from tests/, never a target
# memory reservation. No OEM firmware is needed by this optional test.
build/arm/harness.o: tests/arm_harness.c firmware/adapter.h | build/arm
	$(CROSS)gcc $(CFLAGS_ARM) -c $< -o $@
build/arm-test.elf: build/tx-port.o build/arm/harness.o tests/arm_emulator.ld
	$(CROSS)gcc $(CFLAGS_ARM) -nostdlib -Ttests/arm_emulator.ld build/tx-port.o build/arm/harness.o -Wl,--start-group -lm -lgcc -Wl,--end-group -o $@
build/arm-host-reference.so: src/tx_dsp.c firmware/tx_interpolation.c firmware/adapter.c tests/arm_harness.c | build
	$(CC) $(CFLAGS_HOST) -fPIC -shared $^ -lm -o $@
test-arm: build/arm-test.elf build/arm-host-reference.so
	$(PYTHON) tests/verify_arm.py --elf build/arm-test.elf --host-library build/arm-host-reference.so

clean:
	rm -rf build
