ifeq ($(strip $(DEVKITPRO)),)
$(error DEVKITPRO is not set. Install devkitPro 3DS development tools first.)
endif

include $(DEVKITARM)/3ds_rules

TARGET      := ShieldPhoto
BUILD       := build
SOURCES     := source
INCLUDES    :=
DATA        :=
GRAPHICS    :=
ROMFS       :=

APP_VERSION     := v0.1.2
# Packed CIA title version: (major << 10) | (minor << 4) | micro.
# Use -ver explicitly: makerom 0.19.0 ignored the separate minor argument here.
CIA_VERSION     := 18
# Keep the fixed packager local to this project; do not use makerom 0.19.0,
# whose command-line version macros corrupt the minor title-version field.
MAKEROM         ?= makerom
APP_TITLE       := Shield Photo by Yanis $(APP_VERSION)
APP_DESCRIPTION := Lecteur d'images JPG et PNG avec ajustement automatique
APP_AUTHOR      := Yanis

ARCH     := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS   := -g -Wall -Wextra -O2 -mword-relocations -ffunction-sections -fdata-sections $(ARCH)
CFLAGS   += -I$(DEVKITPRO)/libctru/include -I$(DEVKITPRO)/portlibs/3ds/include -D__3DS__
LDFLAGS  := -specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(BUILD)/$(TARGET).map
LIBS     := -L$(DEVKITPRO)/libctru/lib -L$(DEVKITPRO)/portlibs/3ds/lib -lctru -ljpeg -lpng -lz -lm

.PHONY: all cia clean
all: cia

cia: $(BUILD)/$(TARGET).cia

$(BUILD)/$(TARGET).cia: $(BUILD)/$(TARGET).elf Makefile app.rsf icon.png banner.png assets/silence.wav
	@mkdir -p $(BUILD)
	@bannertool makesmdh -s "$(APP_TITLE)" -l "$(APP_DESCRIPTION)" -p "$(APP_AUTHOR)" -i icon.png -o $(BUILD)/icon.icn
	@bannertool makebanner -i banner.png -a assets/silence.wav -o $(BUILD)/banner.bnr
	@"$(MAKEROM)" -f cia -o $@.tmp -target t -ver $(CIA_VERSION) -desc app:4 -rsf app.rsf -exefslogo -elf $(BUILD)/$(TARGET).elf -icon $(BUILD)/icon.icn -banner $(BUILD)/banner.bnr
	@mv -f $@.tmp $@

$(BUILD)/$(TARGET).elf: $(SOURCES)/main.c include/app_wifi_guard.h $(DEVKITPRO)/portlibs/3ds/include/jpeglib.h $(DEVKITPRO)/portlibs/3ds/include/png.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LIBS)

clean:
	@rm -rf $(BUILD)
