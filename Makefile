ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment")
endif

TARGET := SeedFusion
APP_VERSION := 1.0.3
VERSION := 1.11.0
ADD_TO_HOME := 1
BUILD := build
PREFIX := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
include $(DEVKITPRO)/libounce/switch2_cpu.mk

ARCH := $(SWITCH2_CPU) -mtp=soft -fPIE
CFLAGS := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -Wno-format-truncation -ffunction-sections -fdata-sections \
    -D__SWITCH__ -D__SWITCH2__ -DADD_TO_HOME=$(ADD_TO_HOME) -DSEEDSWAP_VERSION=\"$(VERSION)\" -DAPP_VERSION=\"$(APP_VERSION)\" \
    -I$(DEVKITPRO)/portlibs/switch2/include -I$(DEVKITPRO)/libounce/include -I$(DEVKITPRO)/portlibs/switch/include \
    -Isource -Ilibhaze/include -Ithird_party/fatfs
CXXFLAGS := $(ARCH) -std=gnu++23 -O2 -Wall -Wextra -Wno-format-truncation -ffunction-sections -fdata-sections -fno-rtti \
    -D__SWITCH__ -D__SWITCH2__ \
    -I$(DEVKITPRO)/portlibs/switch2/include -I$(DEVKITPRO)/libounce/include -I$(DEVKITPRO)/portlibs/switch/include \
    -Isource -Ilibhaze/include
LDFLAGS := $(ARCH) -specs=$(DEVKITPRO)/libounce/switch.specs -Wl,--gc-sections
LIBS := -L$(DEVKITPRO)/portlibs/switch2/lib -L$(DEVKITPRO)/libounce/lib -L$(DEVKITPRO)/portlibs/switch/lib \
    -lzstd -lz -ljson-c -lnx -lm -lstdc++

all: $(TARGET).nro

$(BUILD):
	mkdir -p $@

CSOURCES := main model util gfx i18n i18n_table nsp plat_switch font_data compat_game crypto dlcpkg dumpcheck users aoc dlc_game \
    ncz pkg stage fixes compat_words convert mods hosts klfs home home_prebuild vfs_split wb nup nup_stream nupkg titleinfo stand streamsrc ui usbmsc \
    usbmove region_core region
COMPAT := a64 nsofile cmpt compat
HAZE := async_usb_server device_properties event_reactor haze log ptp_object_database ptp_object_heap \
    ptp_responder ptp_responder_mtp_operations ptp_responder_ptp_operations threaded_file_transfer usb_session

OBJS := $(addprefix $(BUILD)/,$(addsuffix .o,$(CSOURCES))) \
    $(addprefix $(BUILD)/compat_,$(addsuffix .o,$(COMPAT))) \
    $(BUILD)/mtpbridge.o $(BUILD)/stb_impl.o $(BUILD)/zbic.o $(BUILD)/sigplugin.o $(BUILD)/standinmod.o \
    $(BUILD)/ff.o $(BUILD)/ffunicode.o \
    $(addprefix $(BUILD)/haze_,$(addsuffix .o,$(HAZE)))
HEADERS := $(wildcard source/*.h) $(wildcard third_party/fatfs/*.h) $(wildcard source/compat/*.h) $(wildcard libhaze/include/*.h) \
    $(wildcard libhaze/include/haze/*.h)

$(BUILD)/%.o: source/%.c $(HEADERS) | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: source/%.cpp $(HEADERS) | $(BUILD)
	$(PREFIX)g++ $(CXXFLAGS) -c $< -o $@

$(BUILD)/compat_%.o: source/compat/%.c $(HEADERS) | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -O3 -c $< -o $@

$(BUILD)/haze_%.o: libhaze/source/%.cpp $(HEADERS) | $(BUILD)
	$(PREFIX)g++ $(CXXFLAGS) -Wno-tautological-compare -Wno-missing-field-initializers -c $< -o $@

$(BUILD)/sigplugin.o: source/sigplugin.S plugin/seedswap-sig.nso | $(BUILD)
	$(PREFIX)gcc $(ARCH) -c $< -o $@

$(BUILD)/standinmod.o: source/standinmod.S standin/standin.nso standin/standin-lang.nso | $(BUILD)
	$(PREFIX)gcc $(ARCH) -c $< -o $@

$(BUILD)/ff.o: third_party/fatfs/ff.c third_party/fatfs/ff.h source/ffconf.h | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -w -c $< -o $@

$(BUILD)/ffunicode.o: third_party/fatfs/ffunicode.c third_party/fatfs/ff.h source/ffconf.h | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -w -c $< -o $@

$(BUILD)/stb_impl.o: source/stb_impl.c source/stb_cfg.h | $(BUILD)
	$(PREFIX)gcc $(filter-out -Werror,$(CFLAGS)) -w -c $< -o $@

$(BUILD)/zbic.o: source/zbic.c source/vendor/zstd-zbic/zstd.inc | $(BUILD)
	$(PREFIX)gcc $(filter-out -Werror,$(CFLAGS)) -w -c $< -o $@.full
	$(PREFIX)objcopy --keep-global-symbol=zbic_decompress $@.full $@

$(BUILD)/$(TARGET).elf: $(OBJS)
	$(PREFIX)g++ $(LDFLAGS) $^ $(LIBS) -o $@

$(BUILD)/$(TARGET).nacp: | $(BUILD)
	$(DEVKITPRO)/tools/bin/nacptool --create "SeedFusion" "Yunwo" "$(APP_VERSION)" $@

$(TARGET).nro: $(BUILD)/$(TARGET).elf $(BUILD)/$(TARGET).nacp assets/icon.jpg
	$(DEVKITPRO)/tools/bin/elf2nro $< $@ --nacp=$(BUILD)/$(TARGET).nacp --icon=assets/icon.jpg

clean:
	rm -rf $(BUILD) $(TARGET).nro

.PHONY: all clean
