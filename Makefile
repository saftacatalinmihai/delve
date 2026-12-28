# Delve: hot-reloadable roguelike platformer on Marshal + raylib.
#   make        build host + game module
#   make hot    rebuild only build/libgame.so (the running host reloads it)
#   make run    build and start
#   make web-deps  fetch the pinned web toolchain into vendor/emsdk and vendor/raylib (once)
#   make web    browser build (desktop and phones) in build/web, with that Emscripten
#               (vendor/emsdk) and raylib source (vendor/raylib)
#   make serve  web build + local server on port 8080, reachable from phones on the same network

CC       := gcc
VENDOR   := vendor/marshal
BUILD    := build
OBJ      := $(BUILD)/obj

# Vendored Marshal is third-party code: build it as-is, warnings off.
VENDOR_CFLAGS := -g -O1 -w -I$(VENDOR)
# Our code: warnings on; vendor headers via -isystem so their warnings stay quiet.
WARN_CFLAGS   := -g -O1 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -isystem $(VENDOR) -Isrc -Ilib/marshal_stream
# Server and browser predict every miner with the same floats: never fuse a multiply and an add.
GAME_CFLAGS   := -std=c99 -ffp-contract=off $(WARN_CFLAGS)
HOST_CFLAGS   := -std=gnu99 $(WARN_CFLAGS) -Wno-sign-compare    # POSIX: dlopen, getpid, unlink

HOST     := $(BUILD)/delve
GAME_SO  := $(BUILD)/libgame.so

MARSHAL_SRCS := $(wildcard $(VENDOR)/*.c)

MARSHAL_OBJS := $(patsubst $(VENDOR)/%.c,$(OBJ)/%.o,$(MARSHAL_SRCS))

.PHONY: all hot run clean web web-deps serve

STREAM := lib/marshal_stream
STREAM_H := $(STREAM)/marshal_stream.h
all: $(HOST) $(GAME_SO)

hot: $(GAME_SO)

# Host links Marshal + single-header Marshal Stream + raylib and exports them (-rdynamic) so the module resolves them at dlopen.
$(HOST): $(MARSHAL_OBJS) $(OBJ)/host.o
	$(CC) -g -rdynamic $^ -o $@ -lraylib -ldl -lpthread -lm -lzstd

$(OBJ)/host.o: $(STREAM_H) src/host.c src/game_hot_api.h $(VENDOR)/marshal_raylib_ui.h | $(OBJ)
	$(CC) $(HOST_CFLAGS) -c src/host.c -o $@

# Write to .tmp then rename, so the host never dlopens a half-written file.
$(GAME_SO): $(STREAM_H) src/multiplayer.h src/multiplayer.c src/talk.h src/talk.c src/motion.h src/game.c src/depths.h src/logbook.h src/interface.h src/sky.h src/sound.h src/game_hot_api.h $(VENDOR)/marshal_raylib_ui.h | $(BUILD)
	$(CC) $(GAME_CFLAGS) -fPIC -shared src/game.c -o $(GAME_SO).tmp -lm && mv $(GAME_SO).tmp $(GAME_SO)

$(OBJ)/%.o: $(VENDOR)/%.c | $(OBJ)
	$(CC) $(VENDOR_CFLAGS) -c $< -o $@

$(BUILD) $(OBJ):
	mkdir -p $@

run: all
	./$(HOST)

clean:
	rm -rf $(OBJ) $(WEB)
	rm -f $(HOST) $(GAME_SO) $(GAME_SO).tmp

# ---- web (Emscripten) ----
# No hot reload in browsers: game.c is linked in statically with src/web_main.c.
# Emscripten and raylib's source live in vendor/emsdk and vendor/raylib, fetched by
# `make web-deps` at pinned versions (too big to commit: about 1.7 GB together).
EMSDK         := $(abspath vendor/emsdk)
export EM_CONFIG := $(EMSDK)/.emscripten
export PATH   := $(EMSDK)/upstream/emscripten:$(wildcard $(EMSDK)/node/*/bin):$(PATH)
EMCC          := emcc
RAYLIB_SRC    := vendor/raylib/src
# raylib 6.2
RAYLIB_COMMIT := 02566453880e06bec97f5b8160fa6fe1e98397ca
EMSDK_VERSION := 7.0.5
WEB           := $(BUILD)/web
WEB_OBJ       := $(WEB)/obj
WEB_RAYLIB    := $(WEB)/libraylib.web.a
WEB_CFLAGS    := -I$(STREAM) -O2 -ffp-contract=off -DPLATFORM_WEB -I$(RAYLIB_SRC)
WEB_MARSHAL_OBJS := $(patsubst $(VENDOR)/%.c,$(WEB_OBJ)/%.o,$(MARSHAL_SRCS))
WEB_LDFLAGS   := -sUSE_GLFW=3 -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=134217728 -sSTACK_SIZE=2097152 \
                 -sFORCE_FILESYSTEM=1 -sEXPORTED_RUNTIME_METHODS=ccall -lidbfs.js -sMINIFY_HTML=0 --shell-file web/shell.html

web: $(WEB)/index.html

GAME_SRC := src/game.c src/game_hot_api.h src/motion.h src/multiplayer.c src/multiplayer.h src/talk.c src/talk.h src/sky.h src/sound.h src/depths.h src/logbook.h src/interface.h $(STREAM)/marshal_stream.h

$(WEB)/index.html: src/browser_stream.h src/wire.h src/web_main.c $(GAME_SRC) $(VENDOR)/marshal_raylib_ui.h web/shell.html $(WEB_MARSHAL_OBJS) $(WEB_RAYLIB)
	$(EMCC) -std=gnu99 $(WEB_CFLAGS) -w -isystem $(VENDOR) -Isrc src/web_main.c src/game.c $(WEB_MARSHAL_OBJS) $(WEB_RAYLIB) $(WEB_LDFLAGS) -o $@

$(WEB_OBJ)/%.o: $(VENDOR)/%.c | $(WEB_OBJ)
	$(EMCC) $(WEB_CFLAGS) -w -I$(VENDOR) -c $< -o $@

# raylib built from source for the web (the system raylib is a desktop library).
$(WEB_RAYLIB): | $(WEB)
	$(MAKE) -C $(RAYLIB_SRC) PLATFORM=PLATFORM_WEB RAYLIB_RELEASE_PATH=$(abspath $(WEB)) CC=emcc AR=emar -B

$(WEB) $(WEB_OBJ):
	mkdir -p $@

web-deps:
	test -d vendor/raylib || git clone https://github.com/raysan5/raylib.git vendor/raylib
	git -C vendor/raylib checkout --quiet $(RAYLIB_COMMIT)
	test -d vendor/emsdk || git clone https://github.com/emscripten-core/emsdk.git vendor/emsdk
	cd vendor/emsdk && ./emsdk install $(EMSDK_VERSION) && ./emsdk activate $(EMSDK_VERSION)

serve: web
	cd $(WEB) && python3 -m http.server 8080 --bind 0.0.0.0

.PHONY: test bench
$(BUILD)/stream_c89_test: tests/stream_test.c $(STREAM_H) | $(BUILD)
	$(CC) -std=c89 -pedantic -D_POSIX_C_SOURCE=200809L -O1 -g -Wall -Wextra -Wsign-compare -Wsign-conversion -fsanitize=address,undefined -I$(STREAM) $< -o $@ -lzstd -lm

$(BUILD)/stream_test: tests/stream_test.c $(STREAM_H) $(MARSHAL_OBJS) | $(BUILD)
	$(CC) -std=c99 -D_POSIX_C_SOURCE=200809L -DMARSHAL_STREAM_USE_MARSHAL -O1 -g -Wall -Wextra -Wsign-compare -Wsign-conversion -fsanitize=address,undefined -I$(STREAM) -isystem $(VENDOR) $< $(MARSHAL_OBJS) -o $@ -lzstd -lm

$(BUILD)/multiplayer_test: tests/multiplayer.c $(GAME_SRC) $(MARSHAL_OBJS) | $(BUILD)
	$(CC) $(GAME_CFLAGS) $< $(MARSHAL_OBJS) -Wl,--wrap=recvfrom -o $@ -lraylib -lm -lzstd

$(BUILD)/room_test: tests/room_test.c tests/crowd_script.h server/room.c server/talk_gate.c server/talk_filter.h server/talk-words.txt src/wire.h $(GAME_SRC) $(MARSHAL_OBJS) | $(BUILD)
	$(CC) $(GAME_CFLAGS) -DMS_LOOPBACK_HOST $< $(MARSHAL_OBJS) -o $@ -lraylib -lpthread -lm -lzstd

# Two whole games in one program, the browser's and the room's; the linker keeps one copy of what they share.
$(OBJ)/client.o: tests/client.c tests/client.h src/browser_stream.h src/wire.h $(GAME_SRC)
	@mkdir -p $(@D)
	$(CC) $(GAME_CFLAGS) -w -c $< -o $@
$(BUILD)/client_test: tests/client_test.c tests/client.h $(OBJ)/client.o server/room.c src/wire.h $(GAME_SRC) $(MARSHAL_OBJS) | $(BUILD)
	$(CC) $(GAME_CFLAGS) -w -DMS_LOOPBACK_HOST $< $(OBJ)/client.o $(MARSHAL_OBJS) -Wl,-z,muldefs -o $@ -lraylib -lpthread -lm -lzstd

$(BUILD)/checkpoint_fault: tests/checkpoint_fault.c server/room.c src/wire.h $(GAME_SRC) $(MARSHAL_OBJS) | $(BUILD)
	$(CC) $(GAME_CFLAGS) -DMS_LOOPBACK_HOST $< $(MARSHAL_OBJS) -Wl,--wrap=rename -o $@ -lraylib -lpthread -lm -lzstd

test: $(BUILD)/stream_c89_test $(BUILD)/stream_test $(BUILD)/multiplayer_test $(BUILD)/room_test $(BUILD)/client_test $(BUILD)/checkpoint_fault
	./$(BUILD)/stream_c89_test
	./$(BUILD)/stream_test
	./$(BUILD)/multiplayer_test
	./$(BUILD)/room_test
	./$(BUILD)/client_test
	./$(BUILD)/checkpoint_fault

bench: $(BUILD)/multiplayer_test
	for n in 2 8 16 32 64 128; do ./$(BUILD)/multiplayer_test $$n || exit 1; done

# The same authoritative simulation without a window: as the browser gateway
# (server), and as a library for server/export_world.py (room).
.PHONY: server room online
ROOM_OBJS := $(patsubst $(VENDOR)/%.c,$(OBJ)/pic/%.o,$(MARSHAL_SRCS))
ROOM_SRC  := server/room.c src/wire.h $(GAME_SRC)
$(OBJ)/pic/%.o: $(VENDOR)/%.c
	@mkdir -p $(@D)
	$(CC) $(VENDOR_CFLAGS) -fPIC -c $< -o $@
server: $(BUILD)/delve-server
$(BUILD)/delve-server: server/server.c server/talk_gate.c server/talk_filter.h $(BUILD)/talk-words.txt $(ROOM_SRC) $(ROOM_OBJS) | $(BUILD)
	$(CC) $(GAME_CFLAGS) -O2 -Wno-unused-function -DMS_LOOPBACK_HOST server/server.c $(ROOM_OBJS) -Wl,-rpath,'$$ORIGIN' -o $@.tmp -lraylib -lpthread -lm -lzstd -lz && mv $@.tmp $@
$(BUILD)/talk-words.txt: server/talk-words.txt | $(BUILD)
	cp $< $@
# Judges chat and signs for the server (--talk-filter), with TypeSafe's help. Needs libcurl's headers.
.PHONY: talk-filter test-talk-filter
talk-filter: $(BUILD)/talk-filter
$(BUILD)/talk-filter: server/talk_filter.c server/talk_filter.h $(BUILD)/talk-words.txt
	$(CC) -std=gnu99 $(WARN_CFLAGS) -O2 -Wsign-compare $< -o $@.tmp -lcurl -lm && mv $@.tmp $@
$(BUILD)/talk_filter_test: tests/talk_filter_test.c server/talk_filter.c server/talk_filter.h server/talk-words.txt | $(BUILD)
	$(CC) -std=gnu99 $(WARN_CFLAGS) -fsanitize=address,undefined $< -o $@ -lcurl -lm
test-talk-filter: $(BUILD)/talk_filter_test talk-filter
	ASAN_OPTIONS=detect_leaks=0 ./$(BUILD)/talk_filter_test
	python3 tests/talk_filter_test.py
room: $(BUILD)/room.so
$(BUILD)/room.so: $(ROOM_SRC) $(ROOM_OBJS) | $(BUILD)
	$(CC) $(GAME_CFLAGS) -O2 -Wno-unused-function -fPIC -shared -DMS_LOOPBACK_HOST server/room.c $(ROOM_OBJS) -Wl,-z,defs -o $@.tmp -lraylib -lpthread -lm -lzstd && mv $@.tmp $@

# What a crowd costs, without sockets: build/bench_wire MINERS crowd|spread human|walk|mine|fight|idle SECONDS
$(BUILD)/bench_wire: tests/bench_wire.c tests/crowd_script.h $(ROOM_SRC) $(ROOM_OBJS) | $(BUILD)
	$(CC) $(GAME_CFLAGS) -O2 -Wno-unused-function -DMS_LOOPBACK_HOST tests/bench_wire.c $(ROOM_OBJS) -o $@ -lraylib -lpthread -lm -lzstd

# Scripted miners over real WebSockets, for a disposable local gateway: build/crowd PORT MINERS SECONDS
$(BUILD)/crowd: tests/crowd.c tests/crowd_script.h $(ROOM_SRC) $(ROOM_OBJS) | $(BUILD)
	$(CC) $(GAME_CFLAGS) -O2 -Wno-unused-function -DMS_LOOPBACK_HOST tests/crowd.c $(ROOM_OBJS) -o $@ -lraylib -lpthread -lm -lzstd

online: server room $(BUILD)/Delve.html
$(BUILD)/Delve.html: $(WEB)/index.html
	$(EMCC) -std=gnu99 $(WEB_CFLAGS) -w -isystem $(VENDOR) -Isrc src/web_main.c src/game.c $(WEB_MARSHAL_OBJS) $(WEB_RAYLIB) $(WEB_LDFLAGS) -sSINGLE_FILE=1 -o $@
