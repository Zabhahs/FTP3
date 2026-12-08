#---------------------------------------------------------------------------------
# bgftpd - background FTP sysmodule for Luma3DS
# Requires devkitARM + libctru (pacman -S 3ds-dev) and makerom on the PATH.
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITARM)/3ds_rules

TARGET		:=	bgftpd
BUILD		:=	build
SOURCES		:=	source

ARCH	:=	-march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
DEFINES	:=	-D__3DS__

CFLAGS	:=	-g -std=gnu11 -Wall -Wextra -Wno-format-truncation \
		-mword-relocations -ffunction-sections -fdata-sections \
		-Os -fomit-frame-pointer \
		$(ARCH) $(DEFINES) $(INCLUDE)

ASFLAGS	:=	-g $(ARCH)
LDFLAGS	=	-specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map),--gc-sections

LIBS	:=	-lctru
LIBDIRS	:=	$(CTRULIB)

#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)
export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
SFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))

export LD	:=	$(CC)
export OFILES	:=	$(CFILES:.c=.o) $(SFILES:.s=.o)
export INCLUDE	:=	$(foreach dir,$(LIBDIRS),-I$(dir)/include) -I$(CURDIR)/$(BUILD)
export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

.PHONY: $(BUILD) clean all

all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).cxi $(TARGET).cia $(TARGET).elf

#---------------------------------------------------------------------------------
else
#---------------------------------------------------------------------------------
.PHONY: all

DEPENDS	:=	$(OFILES:.o=.d)

all	:	$(OUTPUT).cia

$(OUTPUT).cia	:	$(OUTPUT).cxi
	@cd $(TOPDIR) && makerom -f cia -o $(TARGET).cia -content $(TARGET).cxi:0:0
	@echo built ... $(notdir $@)

$(OUTPUT).cxi	:	$(OUTPUT).elf $(TOPDIR)/$(TARGET).rsf
	@makerom -f ncch -rsf $(word 2,$^) -nocodepadding -o $@ -elf $<
	@echo built ... $(notdir $@)

$(OUTPUT).elf	:	$(OFILES)

-include $(DEPENDS)

#---------------------------------------------------------------------------------
endif
#---------------------------------------------------------------------------------
