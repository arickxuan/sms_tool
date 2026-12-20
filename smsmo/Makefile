# smsmo Makefile
#
# Native:
#   make
#
# OpenWrt cross compile (toolchain from the SDK/buildroot):
#   make CROSS=mipsel-openwrt-linux-musl- STAGING_DIR=/path/to/staging_dir
#   make CROSS=... strip
#
# Inside the OpenWrt buildroot, use package.mk with DEPENDS:=+libcurl.

EXE     := smsmo
OBJS    := smsmo.o monitor.o pdu_lib/pdu.o pdu_lib/ucs2_to_utf8.o

CROSS   ?=
CC       = $(CROSS)gcc
STRIP    = $(CROSS)strip
CFLAGS  ?= -O2 -Wall
CPPFLAGS += -I.
LDLIBS   += -lm

ifneq ($(CROSS),)
# OpenWrt SDK: headers and libs come from staging_dir
CPPFLAGS += -I$(STAGING_DIR)/usr/include
LDFLAGS  += -L$(STAGING_DIR)/usr/lib
LDLIBS   += -lcurl
else
PKG_CONFIG ?= pkg-config
CURL_CFLAGS := $(shell $(PKG_CONFIG) --cflags libcurl 2>/dev/null)
CURL_LIBS   := $(shell $(PKG_CONFIG) --libs libcurl 2>/dev/null)
CFLAGS   += $(CURL_CFLAGS)
LDLIBS   += $(CURL_LIBS)
endif

.PHONY: all clean strip

all: $(EXE)

$(EXE): $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(EXE)

strip:
	$(STRIP) -s $(EXE)
