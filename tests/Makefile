# Host-side self-tests. No hardware, no HAL: the real Devices sources are
# compiled against a mock BSP, or are pure logic with no BSP at all.
#
#   make -C tests run

CC      ?= gcc
CFLAGS  ?= -std=c11 -Wall -Wextra -Werror -O2
INCLUDES = -I../Devices -I../Platform -Istubs

NVRAM_SRCS   = test_nvram.c ../Devices/drv_nvram.c ../Devices/drv_eeprom.c
HM_KEY_SRCS  = test_hm_key.c ../Devices/drv_hm_key_decode.c
PCA9535_SRCS = test_pca9535.c ../Devices/drv_pca9535.c
COBS_SRCS    = test_cobs.c ../App/app_cobs.c
COMP_SRCS    = test_compressor.c ../App/SDR/sdr_compressor.c
CMSIS        = ../Middlewares/Third_Party/ARM_CMSIS
BINS = test_nvram test_hm_key test_pca9535 test_cobs test_compressor

.PHONY: all run clean

all: $(BINS)

test_nvram: $(NVRAM_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $(NVRAM_SRCS)

test_hm_key: $(HM_KEY_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $(HM_KEY_SRCS)

test_pca9535: $(PCA9535_SRCS)
	$(CC) $(CFLAGS) -DBSP_LOG_MAX_LEVEL=0 $(INCLUDES) -o $@ $(PCA9535_SRCS)

test_cobs: $(COBS_SRCS)
	$(CC) $(CFLAGS) -I../App $(INCLUDES) -o $@ $(COBS_SRCS)

# stubs_comp: empty IRQ guards. -D__GNUC_PYTHON__ makes CMSIS's arm_math.h build on the host.
test_compressor: $(COMP_SRCS)
	$(CC) $(CFLAGS) -D_DEFAULT_SOURCE -D__GNUC_PYTHON__ -DBSP_LOG_MAX_LEVEL=0 -Istubs_comp -I../App -I../App/SDR \
	    $(INCLUDES) -I$(CMSIS)/Include -I$(CMSIS)/PrivateInclude -o $@ $(COMP_SRCS) -lm

run: $(BINS)
	./test_nvram
	./test_hm_key
	./test_pca9535
	./test_cobs
	./test_compressor

clean:
	rm -f $(BINS)
