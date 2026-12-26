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
APP_VERSION := 0.1.0

ENABLE_FFMOVIE ?= 0
OPENBGI_WIRED  ?= 0

ARCH := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

CFLAGS := -std=c99 -O2 -Wall -Wextra -ffunction-sections \
          $(ARCH) $(DEFINES) -D__SWITCH__

SDL2_CFLAGS := $(shell $(DEVKITPRO)/portlibs/switch/bin/aarch64-none-elf-pkg-config --cflags sdl2)
SDL2_LIBS   := $(shell $(DEVKITPRO)/portlibs/switch/bin/aarch64-none-elf-pkg-config --libs sdl2)

CFLAGS += $(SDL2_CFLAGS)

ifeq ($(OPENBGI_WIRED),1)
  CFLAGS += -DOPENBGI_WIRED=1
endif

ifeq ($(ENABLE_FFMOVIE),1)
  CFLAGS += -DENABLE_FFMOVIE=1
  FFMPEG_LIBS := -lavformat -lavcodec -lavutil -lswscale -lswresample
else
  FFMPEG_LIBS :=
endif

CXXFLAGS := $(CFLAGS) -fno-rtti -fno-exceptions
ASFLAGS  := -g $(ARCH)
LDFLAGS  := -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

LIBS := $(SDL2_LIBS) $(FFMPEG_LIBS) -lEGL -lGLESv2 -lglapi -ldrm_nouveau -lnx -lm

ifeq ($(OPENBGI_WIRED),1)
  LIBDIRS += external/openbgi
  LIBS    := -lopenbgi $(LIBS)
endif

LIBDIRS += $(PORTLIBS) $(LIBNX)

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
$(OUTPUT).elf: $(OFILES)

-include $(DEPENDS)

endif
