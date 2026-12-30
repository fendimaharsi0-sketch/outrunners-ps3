# OutRunners on PS3 (draft): ppu-gcc -> EBOOT.BIN -> PKG.
# Run from this directory with the PSL1GHT env sourced (~/ps3dev-image/env.sh).
# Nothing here touches the repo's other ports: it compiles src/ + runtime/
# as they are, plus ports/ps3/main.c and the PS3 branch of runtime/src/tasks.c.
ROOT		:= ../..
BUILD		:= build
PKGDIR		:= $(BUILD)/pkg

BUILD_TAG	:= b51-qmenu-align
TITLE		:= OutRunners PS3
APPID		:= OUTR00001
CONTENTID	:= UP0001-$(APPID)_00-0000000000000001

# b37-diag: PROFILE_BUS=1 instruments the memory helpers (s32_read/write in
# runtime/src/machine.c) with a bus-time accumulator + call counters, sampled
# into the slice line; PROFILE_BUS=0 (default) builds the control — same tree,
# same restructured helpers, instrumentation compiled out. The flag is a
# command-line variable (make PROFILE_BUS=1), because make does not track -D
# changes: always 'make clean' between the two builds.
PROFILE_BUS	?= 0

PS3DEV		?= /usr/local/ps3dev
PSL1GHT		?= $(PS3DEV)
TINY3D		?= $(HOME)/workspace/tiny3d
HOSTTOOLS	?= $(if $(wildcard $(HOME)/workspace/ps3-tools/bin/sfo),$(HOME)/workspace/ps3-tools/bin,$(PS3DEV)/bin)

HAS_TINY3D	:= $(wildcard $(TINY3D)/lib/libtiny3d.a)

CC		:= ppu-gcc
SPUCC		:= spu-gcc
SPUSTRIP	:= spu-strip
STRIP		:= ppu-strip
# PS3 port: FM muted (S32_FM_MUTE) — the YM3438 never sounds in this game; console
# target is playable, not accuracy (the PC build is the accuracy reference).
CFLAGS		:= -O2 -mcpu=cell -std=gnu11 -Wall -Wno-unused-parameter \
		   -fno-strict-aliasing -fdata-sections -ffunction-sections \
		   -I$(ROOT)/runtime/include -I$(ROOT)/src -I$(ROOT)/src/sound \
		   -I$(PSL1GHT)/ppu/include \
		   $(if $(HAS_TINY3D),-I$(TINY3D)/lib/include,-I$(ROOT)/ports/ps3/compat) \
		   -I$(BUILD)/gen \
		   -DBUILD_TAG=\"$(BUILD_TAG)\" -DS32_FM_MUTE \
		   $(if $(filter 1,$(PROFILE_BUS)),-DS32_PROFILE_BUS)
HOT_CFLAGS	:= $(patsubst -O2,-O3,$(CFLAGS))
SPUCFLAGS	:= -O2 -std=gnu11 -Wall -Wno-unused-parameter \
		   -I$(PSL1GHT)/spu/include -I$(ROOT)/ports/ps3/spu
LDFLAGS		:= -mcpu=cell -Wl,--gc-sections \
		   -L$(PSL1GHT)/ppu/lib $(if $(HAS_TINY3D),-L$(TINY3D)/lib)
LIBS		:= $(if $(HAS_TINY3D),-ltiny3d) -laudio -lrsx -lgcm_sys -lio -lsysutil -lsysmodule -lrt -llv2 -lm

# the game: src/ (all of it, sound program included) + the runtime pieces
# ports/sdl2 uses. NOT the scaffold (runtime/src/v60.c), the byte-order
# check (byte_order.c), the reference data (rom_set.c, game_data.c) or the
# unused rf5c68.c.
SRCS		:= $(ROOT)/ports/ps3/main.c $(ROOT)/ports/ps3/spu_render.c \
		   $(ROOT)/ports/ps3/spu_repack.c $(ROOT)/ports/ps3/rom_provision.c \
		   $(if $(HAS_TINY3D),,$(ROOT)/ports/ps3/compat/tiny3d_compat.c) \
		   $(ROOT)/ports/ps3/pcm_extract.c \
		   $(ROOT)/ports/ps3/tilesets_extract.c \
		   $(ROOT)/ports/ps3/sprites_extract.c \
		   $(ROOT)/ports/ps3/program_extract.c \
		   $(ROOT)/ports/ps3/sound_extract.c \
		   $(wildcard $(ROOT)/src/*.c) $(wildcard $(ROOT)/src/*/*.c) \
		   $(ROOT)/runtime/src/machine.c $(ROOT)/runtime/src/io.c \
		   $(ROOT)/runtime/src/script.c $(ROOT)/runtime/src/sound.c \
		   $(ROOT)/runtime/src/ym3438.c $(ROOT)/runtime/src/memory_census.c \
		   $(ROOT)/runtime/src/tasks.c $(ROOT)/runtime/src/video.c \
		   $(ROOT)/runtime/src/multipcm.c $(ROOT)/runtime/src/sound_chips.c \
		   $(ROOT)/runtime/src/game.c $(ROOT)/runtime/src/assets.c \
		   $(ROOT)/runtime/src/assets_media.c $(ROOT)/runtime/src/assets_midi.c \
		   $(ROOT)/runtime/src/json.c $(ROOT)/runtime/src/png.c \
		   $(ROOT)/runtime/src/inflate.c $(ROOT)/runtime/src/sound_cpu.c

OBJS		:= $(patsubst $(ROOT)/%.c,$(BUILD)/obj/%.o,$(SRCS))
DEPS		:= $(OBJS:.o=.d)

ELF		:= $(BUILD)/outrunners.elf
STRIPPED	:= $(BUILD)/outrunners_stripped.elf
PKGFILE		:= $(BUILD)/outrunners-$(BUILD_TAG).pkg
SPUELF		:= $(BUILD)/gen/video_spu.elf
SPUBINH		:= $(BUILD)/gen/spu_video_bin.h
CRTSHADERSH	:= $(BUILD)/gen/crt_shaders.h
SHADER_DIR	:= $(ROOT)/ports/ps3/shaders
GEN_DEPS	:= $(SPUBINH) $(if $(HAS_TINY3D),,$(CRTSHADERSH))

.PHONY: all clean pkg

all: pkg

# the SPU renderer (Slice 1): video_spu.c -> stripped ELF -> embedded header.
# The PPU's spu_render.c includes the header, so the ELF depends on it.
$(SPUELF): $(ROOT)/ports/ps3/spu/video_spu.c $(ROOT)/ports/ps3/spu/spu_video.h
	@mkdir -p $(BUILD)/gen
	$(SPUCC) $(SPUCFLAGS) -c $(ROOT)/ports/ps3/spu/video_spu.c -o $(BUILD)/gen/video_spu.o
	$(SPUCC) -O2 $(BUILD)/gen/video_spu.o -L$(PSL1GHT)/spu/lib -lsputhread -o $@
	$(SPUSTRIP) $@
	ls -la $@

$(SPUBINH): $(SPUELF)
	python3 $(ROOT)/ports/ps3/spu/gen_bin_h.py $(SPUELF) $@ spu_video_elf

$(BUILD)/gen/post.vpo: $(SHADER_DIR)/post.vcg
	@mkdir -p $(BUILD)/gen
	cgcomp -v $< $@ >/dev/null

$(BUILD)/gen/post%.fpo: $(SHADER_DIR)/post.fcg $(SHADER_DIR)/fpcheck.py
	@mkdir -p $(BUILD)/gen
	cpp -P -DPOST=$* $< > $(BUILD)/gen/post$*.fcg
	cgc -quiet -profile fp40 -o $(BUILD)/gen/post$*.fp40 $(BUILD)/gen/post$*.fcg
	python3 $(SHADER_DIR)/fpcheck.py $(BUILD)/gen/post$*.fp40
	cgcomp -f -Wcg,-nofastprecision $(BUILD)/gen/post$*.fcg $@ >/dev/null

$(BUILD)/gen/blit.fpo: $(SHADER_DIR)/blit.fcg $(SHADER_DIR)/fpcheck.py
	@mkdir -p $(BUILD)/gen
	cgc -quiet -profile fp40 -o $(BUILD)/gen/blit.fp40 $<
	python3 $(SHADER_DIR)/fpcheck.py $(BUILD)/gen/blit.fp40
	cgcomp -f -Wcg,-nofastprecision $< $@ >/dev/null

$(CRTSHADERSH): $(BUILD)/gen/post.vpo $(BUILD)/gen/post1.fpo $(BUILD)/gen/post2.fpo $(BUILD)/gen/post3.fpo $(BUILD)/gen/blit.fpo
	@mkdir -p $(BUILD)/gen
	python3 -c "import sys; out=open(sys.argv[1],'w'); [out.write('static const unsigned char %s[] __attribute__((aligned(128))) = {%s};\n' % (name, ','.join(map(str, open(path,'rb').read())))) for name,path in zip(sys.argv[2::2], sys.argv[3::2])]; out.close()" \
		$@ post_vpo $(BUILD)/gen/post.vpo post1_fpo $(BUILD)/gen/post1.fpo post2_fpo $(BUILD)/gen/post2.fpo post3_fpo $(BUILD)/gen/post3.fpo blit_fpo $(BUILD)/gen/blit.fpo

HOT_OBJS	:= $(addprefix $(BUILD)/obj/, \
		     ports/ps3/main.o ports/ps3/spu_render.o \
		     runtime/src/video.o runtime/src/machine.o runtime/src/game.o \
		     runtime/src/assets.o runtime/src/assets_media.o runtime/src/multipcm.o \
		     runtime/src/sound.o runtime/src/sound_chips.o runtime/src/sound_cpu.o)

$(HOT_OBJS): CFLAGS := $(HOT_CFLAGS)

$(BUILD)/obj/%.o: $(ROOT)/%.c | $(GEN_DEPS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

-include $(DEPS)

$(ELF): $(OBJS)
	@mkdir -p $(BUILD)
	$(CC) $(OBJS) $(LDFLAGS) $(LIBS) -o $@

$(STRIPPED): $(ELF)
	$(STRIP) $(ELF) -o $@
	sprxlinker $@

$(PKGDIR)/USRDIR/EBOOT.BIN: $(STRIPPED)
	@rm -rf $(PKGDIR)
	@mkdir -p $(PKGDIR)/USRDIR
	make_self_npdrm $(STRIPPED) $(PKGDIR)/USRDIR/EBOOT.BIN $(CONTENTID) > /dev/null
	@test -s $(PKGDIR)/USRDIR/EBOOT.BIN || (echo "ERROR: EBOOT.BIN empty" && exit 1)

# The XMB icon is stored as base64 text (ICON0.PNG.b64) — the repo is
# text-only, so decode it on first build and a fresh clone builds as-is.
ICON0.PNG: ICON0.PNG.b64
	tr -d '\r' < ICON0.PNG.b64 | base64 -d > ICON0.PNG

pkg: $(PKGDIR)/USRDIR/EBOOT.BIN ICON0.PNG
	$(HOSTTOOLS)/sfo --title "$(TITLE)" --appid $(APPID) \
		-f $(HOSTTOOLS)/sfo.xml $(PKGDIR)/PARAM.SFO > /dev/null
	cp ICON0.PNG $(PKGDIR)/ICON0.PNG
	@mkdir -p $(PKGDIR)/USRDIR/assets	# all five asset types extract on-device now (Step 2); the PKG carries no assets, just the empty dir the app expects. (Was: cp -r $(ROOT)/assets + 5 rm -rf; the repo no longer ships the ROM-derived assets dir.)
	$(if $(wildcard $(PS3DEV)/bin/pkg.py),python3 $(PS3DEV)/bin/pkg.py,$(HOSTTOOLS)/pkg) -c $(CONTENTID) $(PKGDIR)/ $(PKGFILE) > /dev/null
	ls -la $(PKGFILE)
	$(HOSTTOOLS)/pkg --list $(PKGFILE) | head -n 20

clean:
	rm -rf $(BUILD)
