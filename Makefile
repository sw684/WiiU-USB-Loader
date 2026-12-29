#-------------------------------------------------------------------------------
.SUFFIXES:
#-------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)

#-------------------------------------------------------------------------------
# APP_NAME sets the long name of the application
# APP_SHORTNAME sets the short name of the application
# APP_AUTHOR sets the author of the application
#-------------------------------------------------------------------------------
APP_NAME	:= WiiU USB Loader
APP_SHORTNAME	:= WiiU USB Loader
APP_AUTHOR	:= sw684

include $(DEVKITPRO)/wut/share/wut_rules

#-------------------------------------------------------------------------------
# TARGET is the name of the output
# BUILD is the directory where object files & intermediate files will be placed
# SOURCES is a list of directories containing source code
# DATA is a list of directories containing data files
# INCLUDES is a list of directories containing header files
# CONTENT is the path to the bundled folder that will be mounted as /vol/content/
# ICON is the game icon, leave blank to use default rule
# TV_SPLASH is the image displayed during bootup on the TV, leave blank to use default rule
# DRC_SPLASH is the image displayed during bootup on the DRC, leave blank to use default rule
#-------------------------------------------------------------------------------
TARGET		:=	WiiUUSBLoader
BUILD		:=	build
SOURCES		:=	source wua
DATA		:=	data
INCLUDES	:=	include wua libfat/include
CONTENT		:=
ICON		:=
TV_SPLASH	:=
DRC_SPLASH	:=

#-------------------------------------------------------------------------------
# options for code generation
#-------------------------------------------------------------------------------
# No unwind tables: nothing here catches C++ exceptions, and they'd be 200 KB of the .rpx
CFLAGS	:=	-g -Wall -O2 -ffunction-sections -fno-unwind-tables -fno-asynchronous-unwind-tables \
			$(MACHDEP)

CFLAGS	+=	$(INCLUDE) -D__WIIU__ -D__WUT__

CFLAGS	+=	$(shell $(DEVKITPRO)/portlibs/wiiu/bin/powerpc-eabi-pkg-config --cflags freetype2 harfbuzz)

CXXFLAGS	:= $(CFLAGS) -fno-exceptions

ASFLAGS	:=	-g $(ARCH)
LDFLAGS	=	-g $(ARCH) $(RPXSPECS) -Wl,-Map,$(notdir $*.map)

# Without -lharfbuzz, a third of the app: source/hb_lite.c has what SDL2_ttf needs of it
LIBS	:= -lfat -lmocha $(shell $(DEVKITPRO)/portlibs/wiiu/bin/powerpc-eabi-pkg-config --libs SDL2_image libcurl) -ljpeg -lSDL2_ttf -lfreetype -lbz2 -lpng -lz -lbrotlidec -lbrotlicommon -lSDL2 -lstdc++ -lm -lwut

#-------------------------------------------------------------------------------
# list of directories containing libraries, this must be the top level
# containing include and lib
#-------------------------------------------------------------------------------
LIBDIRS	:= $(PORTLIBS) $(WUT_ROOT) $(WUT_ROOT)/usr $(TOPDIR)/libfat/wiiu

#-------------------------------------------------------------------------------
# no real need to edit anything past this point unless you need to add additional
# rules for different file extensions
#-------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#-------------------------------------------------------------------------------

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)

export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
			$(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES	:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
BINFILES	:=	$(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

#-------------------------------------------------------------------------------
# use CXX for linking C++ projects, CC for standard C
#-------------------------------------------------------------------------------
ifeq ($(strip $(CPPFILES)),)
#-------------------------------------------------------------------------------
	export LD	:=	$(CC)
#-------------------------------------------------------------------------------
else
#-------------------------------------------------------------------------------
	export LD	:=	$(CXX)
#-------------------------------------------------------------------------------
endif
#-------------------------------------------------------------------------------

export FORWARDER	:=	$(CURDIR)/forwarder
export OFILES_BIN	:=	$(addsuffix .o,$(BINFILES)) forwarder.rpx.o
export OFILES_SRC	:=	$(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES 	:=	$(OFILES_BIN) $(OFILES_SRC)
export HFILES_BIN	:=	$(addsuffix .h,$(subst .,_,$(BINFILES))) forwarder_rpx.h

export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			-I$(CURDIR)/$(BUILD)

export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

ifneq (,$(strip $(CONTENT)))
	export APP_CONTENT := $(TOPDIR)/$(CONTENT)
endif

ifneq (,$(strip $(ICON)))
	export APP_ICON := $(TOPDIR)/$(ICON)
else ifneq (,$(wildcard $(TOPDIR)/$(TARGET).png))
	export APP_ICON := $(TOPDIR)/$(TARGET).png
else ifneq (,$(wildcard $(TOPDIR)/icon.png))
	export APP_ICON := $(TOPDIR)/icon.png
endif

ifneq (,$(strip $(TV_SPLASH)))
	export APP_TV_SPLASH := $(TOPDIR)/$(TV_SPLASH)
else ifneq (,$(wildcard $(TOPDIR)/tv-splash.png))
	export APP_TV_SPLASH := $(TOPDIR)/tv-splash.png
else ifneq (,$(wildcard $(TOPDIR)/splash.png))
	export APP_TV_SPLASH := $(TOPDIR)/splash.png
endif

ifneq (,$(strip $(DRC_SPLASH)))
	export APP_DRC_SPLASH := $(TOPDIR)/$(DRC_SPLASH)
else ifneq (,$(wildcard $(TOPDIR)/drc-splash.png))
	export APP_DRC_SPLASH := $(TOPDIR)/drc-splash.png
else ifneq (,$(wildcard $(TOPDIR)/splash.png))
	export APP_DRC_SPLASH := $(TOPDIR)/splash.png
endif

.PHONY: $(BUILD) clean all libfat

#-------------------------------------------------------------------------------
all: $(BUILD)

# libfat (libfat/, patched for Wii U USB speed and alignment) is built first
libfat:
	@$(MAKE) --no-print-directory -C $(CURDIR)/libfat/wiiu BUILD=wiiu_release TOPDIR=$(CURDIR)/libfat

$(BUILD): libfat
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

#-------------------------------------------------------------------------------
clean:
	@echo clean ...
	@rm -fr libfat/wiiu/wiiu_release libfat/wiiu/lib
	@rm -fr $(BUILD) $(TARGET).wuhb $(TARGET).rpx $(TARGET).elf

#-------------------------------------------------------------------------------
else
.PHONY:	all

DEPENDS	:=	$(OFILES:.o=.d)

#-------------------------------------------------------------------------------
# main targets
#-------------------------------------------------------------------------------
all	:	$(OUTPUT).wuhb

$(OUTPUT).wuhb	:	$(OUTPUT).rpx
$(OUTPUT).elf	:	$(OFILES) small/done

# The libraries without their unwind tables, found first through -Lsmall
SMALL_LIBS	:=	$(filter-out stdc++ m wut,$(patsubst -l%,%,$(filter -l%,$(sort $(LIBS)))))
LIBPATHS	:=	-Lsmall $(LIBPATHS)
small/done	:	$(CURDIR)/../Makefile $(wildcard $(TOPDIR)/libfat/wiiu/lib/*.a)
	@mkdir -p small
	@for l in $(SMALL_LIBS); do for d in $(patsubst -L%,%,$(filter-out -Lsmall,$(LIBPATHS))); do \
		if [ -f $$d/lib$$l.a ]; then $(OBJCOPY) -R .eh_frame -R .rela.eh_frame $$d/lib$$l.a small/lib$$l.a || exit 1; break; fi; done; done
	@touch $@

# The .elf keeps the names of all functions, for crash logs; the .rpx only has the ones it needs to be loaded
$(OUTPUT).rpx	:	$(OUTPUT).elf
	@$(OBJCOPY) --strip-unneeded $< small/$(notdir $<)
	@elf2rpl small/$(notdir $<) $@
	@echo built ... $(notdir $@)

$(OFILES_SRC)	: $(HFILES_BIN)

#-------------------------------------------------------------------------------
# you need a rule like this for each extension you use as binary data
#-------------------------------------------------------------------------------
%.bin.o	%_bin.h :	%.bin
#-------------------------------------------------------------------------------
	@echo $(notdir $<)
	@$(bin2o)

%.png.o	%_png.h :	%.png
	@echo $(notdir $<)
	@$(bin2o)

# The program inside each forwarder
forwarder.elf: $(FORWARDER)/forwarder.cpp $(FORWARDER)/../source/title_id.h
	@echo $(notdir $<)
	@$(CXX) -O2 -Wall -ffunction-sections $(MACHDEP) -D__WIIU__ -D__WUT__ -I$(WUT_ROOT)/include $< $(RPXSPECS) -L$(WUT_ROOT)/lib -lwut -o $@

%.rpx.o %_rpx.h : %.rpx
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPENDS)

#-------------------------------------------------------------------------------
endif
#-------------------------------------------------------------------------------
