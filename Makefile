#---------------------------------------------------------------------------------
# ds3switch - devkitA64 + libnx build (based on the libnx application template).
#
#   make              -> ds3switch.nro
#   make USE_HS=0     -> start-screen default speed = Full only (default: Full+High+Super)
#   make EXPLICIT_STATUS=0 -> start-screen default status stage = auto (default: explicit)
#   make test         -> host unit tests (plain gcc, no devkitPro needed)
#   make clean
#---------------------------------------------------------------------------------
.SUFFIXES:

# Host tests do not need devkitPro: handle them before the devkitPro checks.
ifeq ($(MAKECMDGOALS),test)
HOSTCC ?= gcc
test:
	$(HOSTCC) -std=c99 -Wall -Wextra -Wpedantic -Werror -Isource source/ds3.c test/test_host.c -o test_host
	./test_host
.PHONY: test
else

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

#---------------------------------------------------------------------------------
TARGET      :=  ds3switch
BUILD       :=  build
SOURCES     :=  source
DATA        :=  data
INCLUDES    :=  source
APP_TITLE   :=  ds3switch
APP_AUTHOR  :=  ds3switch (protocol: GuillaumeMCK/droidshock3)
APP_VERSION :=  0.1.0

USE_HS      ?=  1
EXPLICIT_STATUS ?= 1

#---------------------------------------------------------------------------------
ARCH    :=  -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

CFLAGS  :=  -g -Wall -Wextra -O2 -ffunction-sections \
            $(ARCH) $(DEFINES)

CFLAGS  +=  $(INCLUDE) -D__SWITCH__ -DUSE_HS=$(USE_HS) -DEXPLICIT_STATUS=$(EXPLICIT_STATUS)

CXXFLAGS := $(CFLAGS) -fno-rtti -fno-exceptions

ASFLAGS :=  -g $(ARCH)
LDFLAGS  =  -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

LIBS    :=  -lnx

LIBDIRS :=  $(PORTLIBS) $(LIBNX)

#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------

export OUTPUT   :=  $(CURDIR)/$(TARGET)
export TOPDIR   :=  $(CURDIR)

export VPATH    :=  $(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
                    $(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR  :=  $(CURDIR)/$(BUILD)

CFILES      :=  $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
SFILES      :=  $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
BINFILES    :=  $(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

export LD   :=  $(CC)

export OFILES_BIN  :=  $(addsuffix .o,$(BINFILES))
export OFILES_SRC  :=  $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES      :=  $(OFILES_BIN) $(OFILES_SRC)
export HFILES_BIN  :=  $(addsuffix .h,$(subst .,_,$(BINFILES)))

export INCLUDE  :=  $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                    $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                    -I$(CURDIR)/$(BUILD)

export LIBPATHS :=  $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

export APP_ICON := $(LIBNX)/default_icon.jpg
export NROFLAGS += --icon=$(APP_ICON) --nacp=$(CURDIR)/$(TARGET).nacp

.PHONY: $(BUILD) clean all

all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile USE_HS=$(USE_HS) EXPLICIT_STATUS=$(EXPLICIT_STATUS)

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf test_host test_host.exe

#---------------------------------------------------------------------------------
else
.PHONY: all

DEPENDS :=  $(OFILES:.o=.d)

all :   $(OUTPUT).nro

$(OUTPUT).nro   :   $(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf   :   $(OFILES)

$(OFILES_SRC)   : $(HFILES_BIN)

%.bin.o %_bin.h :   %.bin
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPENDS)

#---------------------------------------------------------------------------------
endif
endif
