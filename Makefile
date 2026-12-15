#---------------------------------------------------------------------------------
# WiiTTP - devkitPPC / libogc Makefile
#   make              -> boot.dol
#   make NTFS=1       -> also link libntfs (NTFS USB drives)
#   make dist         -> dist/WiiTTP-<version>.zip (OSC / HBC layout)
#   make run          -> send to a Wii running HBC via wiiload (WIILOAD=tcp:<ip>)
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITPPC)),)
$(error "Please set DEVKITPPC in your environment. export DEVKITPPC=<path to>devkitPro/devkitPPC")
endif

include $(DEVKITPPC)/wii_rules

APP_NAME	:=	WiiTTP
VERSION		?=	1.4.2
RELEASE_DATE	:=	$(shell date -u +%Y%m%d%H%M%S)

TARGET		:=	boot
BUILD		:=	build
SOURCES		:=	source
DATA		:=	data
INCLUDES	:=	source
APP_DIR		:=	apps/$(APP_NAME)
DIST_DIR	:=	dist

CFLAGS		=	-g -O2 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation $(MACHDEP) $(INCLUDE) \
			-DAPP_VERSION=\"$(VERSION)\"
CXXFLAGS	=	$(CFLAGS)
LDFLAGS		=	-g $(MACHDEP) -Wl,-Map,$(notdir $@).map

LIBS		:=	-lfat -lwiiuse -lbte -logc -lm
ifeq ($(NTFS),1)
CFLAGS		+=	-DHAVE_NTFS
LIBS		:=	-lntfs $(LIBS)
endif

LIBDIRS		:=	$(PORTLIBS)

#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
			$(foreach dir,$(DATA),$(CURDIR)/$(dir))
export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
BINFILES	:=	$(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

export LD	:=	$(CC)

export OFILES_BIN	:=	$(addsuffix .o,$(BINFILES))
export OFILES_SOURCES	:=	$(CFILES:.c=.o)
export OFILES		:=	$(OFILES_BIN) $(OFILES_SOURCES)
export HFILES		:=	$(addsuffix .h,$(subst .,_,$(BINFILES)))

export INCLUDE	:=	$(foreach dir,$(INCLUDES), -iquote $(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			-I$(CURDIR)/$(BUILD) \
			-I$(LIBOGC_INC)

export LIBPATHS	:=	-L$(LIBOGC_LIB) $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

.PHONY: $(BUILD) clean run dist

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(OUTPUT).elf $(OUTPUT).dol $(DIST_DIR)

run: $(BUILD)
	wiiload $(OUTPUT).dol

dist: $(BUILD)
	@rm -rf $(DIST_DIR)/stage
	@mkdir -p $(DIST_DIR)/stage/$(APP_DIR)
	@cp $(OUTPUT).dol $(DIST_DIR)/stage/$(APP_DIR)/boot.dol
	@cp $(APP_DIR)/icon.png $(DIST_DIR)/stage/$(APP_DIR)/icon.png
	@sed -e 's|<version>.*</version>|<version>$(VERSION)</version>|' \
	     -e 's|<release_date>.*</release_date>|<release_date>$(RELEASE_DATE)</release_date>|' \
	     $(APP_DIR)/meta.xml > $(DIST_DIR)/stage/$(APP_DIR)/meta.xml
	@cd $(DIST_DIR)/stage && zip -qr ../$(APP_NAME)-$(VERSION).zip apps
	@rm -rf $(DIST_DIR)/stage
	@echo built $(DIST_DIR)/$(APP_NAME)-$(VERSION).zip

#---------------------------------------------------------------------------------
else
#---------------------------------------------------------------------------------

DEPENDS	:=	$(OFILES:.o=.d)

$(OUTPUT).dol: $(OUTPUT).elf
$(OUTPUT).elf: $(OFILES)

$(OFILES_SOURCES) : $(HFILES)

%.html.o %_html.h : %.html
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPENDS)

#---------------------------------------------------------------------------------
endif
#---------------------------------------------------------------------------------
