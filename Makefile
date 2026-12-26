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
INCLUDES    := source external/openbgi/include

APP_TITLE   := OpenBGI Switch
APP_AUTHOR  := OpenBGI Switch Contributors
APP_VERSION := 0.3.0

ARCH := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

PKG_CONFIG  := $(DEVKITPRO)/portlibs/switch/bin/aarch64-none-elf-pkg-config
SDL2_CFLAGS := $(shell $(PKG_CONFIG) --cflags sdl2)
SDL2_LIBS   := $(shell $(PKG_CONFIG) --static --libs sdl2)
FT_LIBS     := $(shell $(PKG_CONFIG) --static --libs freetype2)

OPENBGI_LIB := $(TOPDIR)/external/openbgi/bin/linux/libopenbgi-arm64.a

CFLAGS := -std=c99 -O2 -Wall -Wextra -ffunction-sections \
          $(ARCH) $(DEFINES) -D__SWITCH__ -D_POSIX_C_SOURCE=200809L $(SDL2_CFLAGS)

CXXFLAGS := $(CFLAGS) -fno-rtti -fno-exceptions
ASFLAGS  := -g $(ARCH)
LDFLAGS  := -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

LIBS := $(OPENBGI_LIB) $(FT_LIBS) $(SDL2_LIBS) -lEGL -lGLESv2 -lglapi -ldrm_nouveau -lnx -lm

LIBDIRS := $(PORTLIBS) $(LIBNX)

#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT  := $(CURDIR)/$(TARGET)
export TOPDIR  := $(CURDIR)
export VPATH   := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
                  $(foreach dir,$(DATA),$(CURDIR)/$(dir))
export DEPSDIR := $(CURDIR)/$(BUILD)

CFILES   := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES   := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))

export LD      := $(CC)
export OFILES  := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export INCLUDE := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                  $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                  -I$(CURDIR)/$(BUILD)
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

$(OUTPUT).nro: $(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf: $(OFILES) $(OPENBGI_LIB)

-include $(DEPENDS)

endif
