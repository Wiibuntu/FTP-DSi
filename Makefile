#---------------------------------------------------------------------------------
.SUFFIXES:
#---------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITPRO)),)
export DEVKITPRO := /opt/devkitpro
endif

ifeq ($(strip $(DEVKITARM)),)
export DEVKITARM := $(DEVKITPRO)/devkitARM
endif

ifeq ($(strip $(LIBNDS)),)
export LIBNDS := $(DEVKITPRO)/libnds
endif

ifeq ($(strip $(PORTLIBS)),)
export PORTLIBS := $(DEVKITPRO)/portlibs/nds
endif

include $(DEVKITARM)/ds_rules

#---------------------------------------------------------------------------------
# Project settings
#---------------------------------------------------------------------------------
TARGET   := DSI_FTP_SERVER
BUILD    := build
SOURCES  := source
INCLUDES := include build
DATA     :=
GRAPHICS :=
AUDIO    :=
ICON     := icon.bmp
NITRO    :=

#---------------------------------------------------------------------------------
# Code generation options
#---------------------------------------------------------------------------------
ARCH := -march=armv5te -mtune=arm946e-s -marm

CFLAGS := -g -Wall -Wextra -O3 -ffast-math -fomit-frame-pointer -ffunction-sections -fdata-sections \
	$(ARCH)
CFLAGS += $(INCLUDE) -DARM9 -D__NDS__
CXXFLAGS := $(CFLAGS) -std=gnu++17 -fno-rtti -fno-exceptions
ASFLAGS := -g $(ARCH)
LDFLAGS := -specs=ds_arm9.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

#---------------------------------------------------------------------------------
# Libraries
#---------------------------------------------------------------------------------
LIBS := -lnds9 -ldswifi9 -lfat

LIBDIRS := $(PORTLIBS) $(LIBNDS)

#---------------------------------------------------------------------------------
# Build rules
#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT := $(CURDIR)/$(TARGET)
export VPATH := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR := $(CURDIR)/$(BUILD)

CFILES := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
BINFILES := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.bin)))

ifeq ($(strip $(CPPFILES)),)
export LD := $(CC)
else
export LD := $(CXX)
endif

export OFILES := $(BINFILES:.bin=.o) \
	$(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)

export INCLUDE := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
	$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
	-I$(CURDIR)/$(BUILD)

export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

.PHONY: all clean gen_assets $(BUILD)

ROOT_DIR := $(CURDIR)

all: $(BUILD)
	@$(MAKE) --no-print-directory -C "$(ROOT_DIR)/$(BUILD)" -f "$(ROOT_DIR)/Makefile" ROOT_DIR="$(ROOT_DIR)"

$(BUILD):
	@[ -d "$@" ] || mkdir -p "$@"

clean:
	@echo clean ...
	@rm -fr "$(BUILD)" "$(TARGET).elf" "$(TARGET).nds" "$(TARGET).ds.gba" "$(SOURCES)/assets_generated.c" "$(SOURCES)/assets_generated.h"

else

DEPENDS := $(OFILES:.o=.d)

$(OUTPUT).nds : $(OUTPUT).elf

$(OUTPUT).elf : $(OFILES)

%.o : %.bin
	@echo $(notdir $<)
	$(bin2o)

-include $(DEPENDS)

endif
#---------------------------------------------------------------------------------
