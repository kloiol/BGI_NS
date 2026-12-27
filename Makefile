#---------------------------------------------------------------------------------
# OpenBGI Nintendo Switch (.nro) Host Makefile (devkitA64 + libnx + switch-sdl2)
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=/opt/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

TARGET      := openbgi-switch
BUILD       := build
SOURCES     := source
DATA        := data

APP_TITLE   := OpenBGI Switch
APP_AUTHOR  := OpenBGI Switch Contributors
APP_VERSION := 0.46.0
APP_ICON    := $(TOPDIR)/icon.jpg

ARCH := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

PKG_CONFIG  := $(DEVKITPRO)/portlibs/switch/bin/aarch64-none-elf-pkg-config
SDL2_CFLAGS := $(shell $(PKG_CONFIG) --cflags sdl2)
SDL2_LIBS   := $(shell $(PKG_CONFIG) --static --libs sdl2)
FT_LIBS     := $(shell $(PKG_CONFIG) --static --libs freetype2)
VORBIS_LIBS := $(shell $(PKG_CONFIG) --exists vorbisfile 2>/dev/null && $(PKG_CONFIG) --static --libs vorbisfile)
FFMPEG_PKGS := libavformat libavcodec libswscale libswresample libavutil
FFMPEG_LIBS := $(shell $(PKG_CONFIG) --exists $(FFMPEG_PKGS) 2>/dev/null && $(PKG_CONFIG) --static --libs $(FFMPEG_PKGS))
CURL_CFLAGS := $(shell $(PKG_CONFIG) --exists libcurl 2>/dev/null && $(PKG_CONFIG) --cflags libcurl)
CURL_LIBS   := $(shell $(PKG_CONFIG) --exists libcurl 2>/dev/null && $(PKG_CONFIG) --static --libs libcurl)
CURL_DEF    := $(shell $(PKG_CONFIG) --exists libcurl 2>/dev/null && echo -DHAVE_LIBCURL=1)
JPEG_CFLAGS := $(shell $(PKG_CONFIG) --exists libjpeg 2>/dev/null && $(PKG_CONFIG) --cflags libjpeg)
JPEG_LIBS   := $(shell if $(PKG_CONFIG) --exists libjpeg 2>/dev/null; then $(PKG_CONFIG) --static --libs libjpeg; elif [ -f "$(PORTLIBS)/include/jpeglib.h" ]; then echo -ljpeg; fi)
JPEG_DEF    := $(shell if $(PKG_CONFIG) --exists libjpeg 2>/dev/null || [ -f "$(PORTLIBS)/include/jpeglib.h" ]; then echo -DHAVE_LIBJPEG=1; fi)

OPENBGI_LIB := $(TOPDIR)/external/openbgi/bin/linux/libopenbgi-arm64.a

INCLUDE_DIRS := -I$(TOPDIR)/source \
                -I$(TOPDIR)/external/openbgi/include \
                -I$(LIBNX)/include \
                -I$(PORTLIBS)/include

CFLAGS := -std=c99 -O3 -fomit-frame-pointer -ftree-vectorize \
          -Wall -Wextra -ffunction-sections -fdata-sections \
          $(ARCH) $(DEFINES) -D__SWITCH__ -D_POSIX_C_SOURCE=200809L $(CURL_DEF) $(JPEG_DEF) \
          $(SDL2_CFLAGS) $(CURL_CFLAGS) $(JPEG_CFLAGS) $(INCLUDE_DIRS)

CXXFLAGS := $(CFLAGS) -fno-rtti -fno-exceptions
ASFLAGS  := -g $(ARCH)
LDFLAGS  := -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,--gc-sections -Wl,-Map,$(notdir $*.map)

LIBS := $(OPENBGI_LIB) $(FFMPEG_LIBS) $(VORBIS_LIBS) $(FT_LIBS) $(SDL2_LIBS) $(CURL_LIBS) $(JPEG_LIBS) -lEGL -lGLESv2 -lglapi -ldrm_nouveau -lnx -lm

LIBDIRS := $(PORTLIBS) $(LIBNX)

#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT   := $(CURDIR)/$(TARGET)
export TOPDIR   := $(CURDIR)
export APP_TITLE
export APP_AUTHOR
export APP_VERSION
export APP_ICON := $(CURDIR)/icon.jpg
export NROFLAGS := --nacp=$(CURDIR)/$(TARGET).nacp --icon=$(CURDIR)/icon.jpg
export VPATH    := $(CURDIR)/$(SOURCES)
export DEPSDIR  := $(CURDIR)/$(BUILD)

# Explicitly list active host sources so leftover files from earlier versions are ignored
CFILES   := main.c host_files.c host_log.c host_font.c host_settings.c host_menu.c host_library.c

export LD       := $(CC)
export OFILES   := $(CFILES:.c=.o)
export INCLUDE  := $(INCLUDE_DIRS) -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

.PHONY: $(BUILD) clean all

all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf

else

.PHONY: all

DEPENDS := $(OFILES:.o=.d)

all: $(OUTPUT).nro

$(OUTPUT).nro: $(OUTPUT).elf $(OUTPUT).nacp $(APP_ICON)
$(OUTPUT).elf: $(OFILES) $(OPENBGI_LIB)

-include $(DEPENDS)

endif
