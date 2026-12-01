###########################################################

ifeq (,$(PLATFORM))
PLATFORM=$(UNION_PLATFORM)
endif

ifeq (,$(PLATFORM))
	$(error please specify PLATFORM, eg. PLATFORM=trimui make)
endif

ifeq (,$(CROSS_COMPILE))
	$(error missing CROSS_COMPILE for this toolchain)
endif

###########################################################

include ../../$(PLATFORM)/platform/makefile.env
SDL?=SDL

###########################################################

TARGET = minarch
INCDIR = -I. -I./libretro-common/include/ -I../common/ -I../../$(PLATFORM)/platform/
INCDIR += -I./rcheevos/include -I./rcheevos/src -I./rcheevos/src/rapi -I./rcheevos/src/rcheevos -I./rcheevos/src/rhash
SOURCE = $(TARGET).c ra.c ra_chd.c ../common/scaler.c ../common/utils.c ../common/api.c ../../$(PLATFORM)/platform/platform.c

RC = rcheevos/src
RCSOURCE = $(RC)/rc_client.c $(RC)/rc_compat.c $(RC)/rc_util.c $(RC)/rc_version.c $(RC)/rc_libretro.c \
	$(RC)/rapi/rc_api_common.c $(RC)/rapi/rc_api_info.c $(RC)/rapi/rc_api_runtime.c $(RC)/rapi/rc_api_user.c $(RC)/rapi/rc_api_editor.c \
	$(RC)/rcheevos/alloc.c $(RC)/rcheevos/condition.c $(RC)/rcheevos/condset.c $(RC)/rcheevos/consoleinfo.c $(RC)/rcheevos/format.c \
	$(RC)/rcheevos/lboard.c $(RC)/rcheevos/memref.c $(RC)/rcheevos/operand.c $(RC)/rcheevos/rc_validate.c $(RC)/rcheevos/richpresence.c \
	$(RC)/rcheevos/runtime.c $(RC)/rcheevos/runtime_progress.c $(RC)/rcheevos/trigger.c $(RC)/rcheevos/value.c \
	$(RC)/rhash/aes.c $(RC)/rhash/cdreader.c $(RC)/rhash/hash.c $(RC)/rhash/md5.c

CHDR = libchdr
INCDIR += -I./$(CHDR)/include -I./$(CHDR)/src -I./$(CHDR)/deps/lzma-26.02/include -I./$(CHDR)/deps/miniz-3.1.2 -I./$(CHDR)/deps/zstd-1.5.7
CHDSOURCE = $(CHDR)/src/libchdr_bitstream.c $(CHDR)/src/libchdr_cdrom.c $(CHDR)/src/libchdr_chd.c \
	$(CHDR)/src/libchdr_codec_avhuff.c $(CHDR)/src/libchdr_codec_cdfl.c $(CHDR)/src/libchdr_codec_cdlz.c \
	$(CHDR)/src/libchdr_codec_cdzl.c $(CHDR)/src/libchdr_codec_cdzs.c $(CHDR)/src/libchdr_codec_flac.c \
	$(CHDR)/src/libchdr_codec_huff.c $(CHDR)/src/libchdr_codec_lzma.c $(CHDR)/src/libchdr_codec_zlib.c \
	$(CHDR)/src/libchdr_codec_zstd.c $(CHDR)/src/libchdr_flac.c $(CHDR)/src/libchdr_huffman.c \
	$(CHDR)/deps/lzma-26.02/src/LzmaDec.c $(CHDR)/deps/miniz-3.1.2/miniz.c $(CHDR)/deps/zstd-1.5.7/zstddeclib.c

CC = $(CROSS_COMPILE)gcc
CFLAGS   = $(ARCH) -fomit-frame-pointer
CFLAGS  += $(INCDIR) -DPLATFORM=\"$(PLATFORM)\" -DUSE_$(SDL) -Ofast -std=gnu99 -DRC_DISABLE_LUA -DRC_CLIENT_SUPPORTS_HASH -DVERIFY_BLOCK_CRC=0
CFLAGS	+= -Os -flto
LDFLAGS	 = -ldl $(LIBS) -lmsettings -l$(SDL) -l$(SDL)_image -l$(SDL)_ttf -lpthread -lm -lz
# CFLAGS  += -Wall -Wno-unused-variable -Wno-unused-function -Wno-format-overflow
# CFLAGS  += -fsanitize=address -fno-common
# LDFLAGS += -lasan

BUILD_DATE!=date +%Y.%m.%d
BUILD_HASH!=cat ../../hash.txt
CFLAGS += -DBUILD_DATE=\"${BUILD_DATE}\" -DBUILD_HASH=\"${BUILD_HASH}\"

# CFLAGS += -DBUILD_DATE=\"20230326\" -DBUILD_HASH=\"d34db33f\"

PRODUCT= build/$(PLATFORM)/$(TARGET).elf

all: libretro-common rcheevos libchdr $(PREFIX)/include/msettings.h
	mkdir -p build/$(PLATFORM)
	$(CC) $(SOURCE) $(RCSOURCE) $(CHDSOURCE) -o $(PRODUCT) $(CFLAGS) $(LDFLAGS)
	$(CC) filesrv.c -o build/$(PLATFORM)/filesrv.elf $(ARCH) -Os -std=gnu99 -lpthread
	$(CC) raprofile.c -o build/$(PLATFORM)/raprofile.elf $(ARCH) -Os -std=gnu99
	$(CC) musicd.c -o build/$(PLATFORM)/musicd.elf $(ARCH) -Os -std=gnu99
clean:
	rm -f $(PRODUCT) build/$(PLATFORM)/filesrv.elf build/$(PLATFORM)/raprofile.elf build/$(PLATFORM)/musicd.elf

libretro-common:
	git clone https://github.com/libretro/libretro-common

rcheevos:
	git clone --depth 1 --branch v11.6.0 https://github.com/RetroAchievements/rcheevos
	
libchdr:
	git clone https://github.com/rtissera/libchdr
	cd libchdr && git checkout 47d794151b2b64f6aba60304e6480f4f5a2bc24b

$(PREFIX)/include/msettings.h:
	cd /root/workspace/$(PLATFORM)/libmsettings && make