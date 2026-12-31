CXX ?= clang++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Isrc -Ithird_party/googlepinyin/include -DTARGET_SIM=1
LDFLAGS ?= -lcurl -lz -lpthread

# Optional FreeType2 detection on host
FT_CFLAGS := $(shell pkg-config --cflags freetype2 2>/dev/null)
FT_LIBS   := $(shell pkg-config --libs freetype2 2>/dev/null)
ifneq ($(strip $(FT_LIBS)),)
    CXXFLAGS += -DHAVE_FREETYPE=1 $(FT_CFLAGS)
    LDFLAGS  += $(FT_LIBS)
endif

BUILD_DIR := build/sim
DIST_DIR  := dist/weread4kindle

GP_SRCS := $(wildcard third_party/googlepinyin/src/*.cpp)
GP_OBJS := $(patsubst %.cpp,$(BUILD_DIR)/%.o,$(GP_SRCS))

CORE_SRCS := \
	src/core/log.cpp \
	src/core/config.cpp \
	src/core/json.cpp \
	src/render/canvas.cpp \
	src/render/image.cpp \
	src/render/pdf_writer.cpp \
	src/render/qrcode.cpp \
	src/render/font_engine.cpp \
	src/render/paginator.cpp \
	src/weread/crypto.cpp \
	src/weread/http_client.cpp \
	src/weread/auth.cpp \
	src/weread/api.cpp \
	src/weread/dict_service.cpp \
	src/weread/dict_wifi_server.cpp \
	src/weread/download_manager.cpp \
	src/weread/sync.cpp \
	src/ui/app.cpp \
	src/ui/login_view.cpp \
	src/ui/pinyin_engine.cpp \
	src/ui/pinyin_keyboard.cpp \
	src/ui/search_view.cpp \
	src/ui/shelf_view.cpp \
	src/ui/profile_view.cpp \
	src/ui/reader_view.cpp \
	src/hal/sim_display.cpp \
	src/hal/sim_input.cpp

CORE_OBJS := $(patsubst %.cpp,$(BUILD_DIR)/%.o,$(CORE_SRCS)) $(GP_OBJS)

.PHONY: all sim test cli kindle package deploy clean

all: sim cli test

$(BUILD_DIR)/third_party/googlepinyin/%.o: third_party/googlepinyin/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) -std=c++11 -O2 -w -Ithird_party/googlepinyin/include -c $< -o $@

$(BUILD_DIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@

-include $(CORE_OBJS:.o=.d) $(BUILD_DIR)/src/main.d $(BUILD_DIR)/src/tools/weread_cli.d $(BUILD_DIR)/tests/unit_tests.d

sim: $(BUILD_DIR)/weread4kindle
$(BUILD_DIR)/weread4kindle: $(CORE_OBJS) $(BUILD_DIR)/src/main.o
	$(CXX) $^ -o $@ $(LDFLAGS)

cli: $(BUILD_DIR)/weread_cli
$(BUILD_DIR)/weread_cli: $(CORE_OBJS) $(BUILD_DIR)/src/tools/weread_cli.o
	$(CXX) $^ -o $@ $(LDFLAGS)

test: $(BUILD_DIR)/weread_tests
	./$(BUILD_DIR)/weread_tests

$(BUILD_DIR)/weread_tests: $(CORE_OBJS) $(BUILD_DIR)/tests/unit_tests.o
	$(CXX) $^ -o $@ $(LDFLAGS)

kindle:
	@python3 -c 'import json, os; p="data/config.json"; tok=json.load(open(p)).get("github_token","") if os.path.exists(p) else ""; bs=[str(ord(c) ^ ((0x5A + i * 13) & 0xFF)) for i,c in enumerate(tok)]; open("src/core/builtin_token.inc","w").write("static constexpr uint8_t kBuiltinGhTok[] = {" + (", ".join(bs) if bs else "0") + "};\nstatic constexpr size_t kBuiltinGhTokLen = " + str(len(bs)) + ";\n")'
	@docker build -f docker/Dockerfile.kindle-voyage -t weread4kindle-builder . ; rc=$$?; rm -f src/core/builtin_token.inc; exit $$rc
	@mkdir -p dist/bin
	docker run --rm -v "$$(pwd)/dist/bin:/out" weread4kindle-builder cp /src/build/weread4kindle /out/weread4kindle
	@chmod +x dist/bin/weread4kindle
	@echo "Built static ARMv7 Kindle Voyage binary: dist/bin/weread4kindle"

package: kindle
	@rm -rf $(DIST_DIR)
	@mkdir -p $(DIST_DIR)/bin
	cp -R kual/weread4kindle/* $(DIST_DIR)/
	cp dist/bin/weread4kindle $(DIST_DIR)/bin/weread4kindle
	@chmod +x $(DIST_DIR)/bin/start.sh $(DIST_DIR)/bin/weread4kindle
	@echo "Packaged KUAL extension at $(DIST_DIR)"

deploy: package
	./scripts/deploy_kindle.sh

clean:
	rm -rf build dist
