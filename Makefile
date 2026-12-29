.DEFAULT_GOAL := all

CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -pthread -fPIC -MMD -MP

DEFINES = \
    -DVBOX \
    -DRT_OS_WINDOWS \
    -DVMSVGA3D_DIRECT3D \
    -DVBOX_VMSVGA3D_WITH_WINE_OPENGL \
    -DVBOX_WITH_VMSVGA \
    -DVBOX_WITH_VMSVGA3D \
    -DIN_RING3 \
    -DLOG_GROUP=LOG_GROUP_DEV_VMSVGA

INCLUDES_ORACLE = \
    -Iinclude \
    -I. \
    -Ivbox_headers \
    -Ishim/include \
    -Ishim/include/VBox \
    -Ishim/include/iprt \
    -Ishim/include/vmsvga \
    -Ishim/include/mock \
    -Itools/include

INCLUDES_VLKN = \
    -Iinclude \
    -Iinclude/internal \
    -Ishim/include \
    -Idata \
    -Itools/include

BUILD_DIR = build
BIN_DIR = bin
LIB_DIR = lib
DATA_DIR = data

# Oracle Objects
ORACLE_OBJS = \
    $(BUILD_DIR)/DevVGA-SVGA3d-win.o \
    $(BUILD_DIR)/mock_d3d9.o \
    $(BUILD_DIR)/vbox_shim.o \
    $(BUILD_DIR)/svga3d-oracle.o

# SVGA3=VLKN Engine Objects
# Core rendering library: FIFO decode, surfaces, contexts, shader
# translation, Vulkan backend. No QEMU code, no QEMU headers.
DXVK_DIR = third_party/dxvk
DXVK_DXBC_OBJS = $(patsubst $(DXVK_DIR)/dxbc/%.cpp,$(BUILD_DIR)/dxvk_%.o,$(wildcard $(DXVK_DIR)/dxbc/*.cpp))
DXVK_SPIRV_OBJS = $(patsubst $(DXVK_DIR)/spirv/%.cpp,$(BUILD_DIR)/dxvk_%.o,$(wildcard $(DXVK_DIR)/spirv/*.cpp))

VLKN_OBJS = \
    $(BUILD_DIR)/vlkn_dispatch.o \
    $(BUILD_DIR)/vlkn_mock_dispatch.o \
    $(BUILD_DIR)/vlkn_backend.o \
    $(BUILD_DIR)/svga3_surface.o \
    $(BUILD_DIR)/svga3_context.o \
    $(BUILD_DIR)/svga3_fifo.o \
    $(BUILD_DIR)/svga3_dx.o \
    $(BUILD_DIR)/svga3_dx_draw.o \
    $(BUILD_DIR)/svga3_dx_query.o \
    $(BUILD_DIR)/svga3_dx_state.o \
    $(BUILD_DIR)/svga3_dx_shader.o \
    $(DXVK_DXBC_OBJS) \
    $(DXVK_SPIRV_OBJS) \
    $(BUILD_DIR)/svga3_gb.o \
    $(BUILD_DIR)/svga3_device.o \
    $(BUILD_DIR)/svga3_shader_translator.o \
    $(BUILD_DIR)/svga3_guest_mem.o

# QEMU host adapter: QEMU device emulation + Svga3HostAdapter glue.
# Adding another VM host means a new adapter file, not core edits.
QEMU_ADAPTER_OBJS = \
    $(BUILD_DIR)/qemu_vmsvga.o \
    $(BUILD_DIR)/qemu_adapter.o
QEMU_ADAPTER_LIB = $(LIB_DIR)/libsvga3_qemu_adapter.a

ORACLE_TARGET = $(BIN_DIR)/svga3d-oracle
VLKN_LIB = $(LIB_DIR)/libsvga3_vlkn.a
VLKN_TEST_TARGET = $(BIN_DIR)/test_svga3_vlkn
REAL_VULKAN_TEST_TARGET = $(BIN_DIR)/test_real_vulkan
SHADER_TRANSLATION_TEST_TARGET = $(BIN_DIR)/test_shader_translation
TRANSLATOR_NOVULKAN_TEST_TARGET = $(BIN_DIR)/test_translator_novulkan
SHADER_TEST_TARGET = $(BIN_DIR)/test_shader_execution
GUEST_MEM_TEST_TARGET = $(BIN_DIR)/test_guest_memory
MALFORMED_INPUT_TEST_TARGET = $(BIN_DIR)/test_malformed_inputs
VERIFIED_RENDERING_TEST_TARGET = $(BIN_DIR)/test_verified_rendering
PRESENTATION_TEST_TARGET = $(BIN_DIR)/test_presentation
QEMU_TEST_TARGET = $(BIN_DIR)/test_qemu_integration
DX_TEST_TARGET = $(BIN_DIR)/test_dx_path
LIB_QEMU_SVGA3D = $(LIB_DIR)/libqemu_svga3d.so

.PHONY: preload-lab preload-lab-release all clean test test-oracle test-vlkn test-real-vulkan test-shader-translation test-shader test-guest-mem test-verified-rendering test-presentation test-qemu test-piglit harness-loop acceptance dump

build-tests: $(BIN_DIR)/test_dx_pipeline_cache $(BIN_DIR)/test_resource_limits $(BIN_DIR)/test_atomic_commands $(BIN_DIR)/test_query_state $(BIN_DIR)/test_dx_queries $(BIN_DIR)/test_fifo_framing $(DX_TEST_TARGET) $(BIN_DIR)/test_preload_fifo $(BIN_DIR)/test_preload_fence $(BIN_DIR)/test_buffer_ordering $(BIN_DIR)/test_gb_objects $(VLKN_LIB) $(QEMU_ADAPTER_LIB) $(VLKN_TEST_TARGET) $(REAL_VULKAN_TEST_TARGET) $(SHADER_TRANSLATION_TEST_TARGET) $(TRANSLATOR_NOVULKAN_TEST_TARGET) $(SHADER_TEST_TARGET) $(GUEST_MEM_TEST_TARGET) $(VERIFIED_RENDERING_TEST_TARGET) $(PRESENTATION_TEST_TARGET) $(QEMU_TEST_TARGET) $(MALFORMED_INPUT_TEST_TARGET) $(BIN_DIR)/test_dx_pixels

.PHONY: all production build-tests oracle
all: production
production: $(VLKN_LIB) $(QEMU_ADAPTER_LIB)
oracle: $(ORACLE_TARGET)

# Oracle Binary
$(ORACLE_TARGET): $(ORACLE_OBJS) | $(BIN_DIR) $(DATA_DIR)
	$(CXX) $(CXXFLAGS) $(ORACLE_OBJS) -o $@

$(BUILD_DIR)/DevVGA-SVGA3d-win.o: DevVGA-SVGA3d-win.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(DEFINES) $(INCLUDES_ORACLE) -c $< -o $@

$(BUILD_DIR)/mock_d3d9.o: shim/src/mock_d3d9.cpp shim/include/mock/mock_d3d9.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(DEFINES) $(INCLUDES_ORACLE) -c $< -o $@

$(BUILD_DIR)/vbox_shim.o: shim/src/vbox_shim.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(DEFINES) $(INCLUDES_ORACLE) -c $< -o $@

$(BUILD_DIR)/svga3d-oracle.o: tools/svga3d-oracle.cpp tools/include/svga3d_tables.h shim/include/mock/mock_d3d9.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(DEFINES) $(INCLUDES_ORACLE) -c $< -o $@

# Mock implementation stays separately compiled to preserve the public forceMock API.
$(BUILD_DIR)/vlkn_mock_dispatch.o: src/vlkn_mock_dispatch.cpp include/internal/vlkn_mock_dispatch.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/guest_vmsvga_driver.o: tests/support/guest_vmsvga_driver.cpp tests/support/guest_vmsvga_driver.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

# SVGA3=VLKN Library
$(VLKN_LIB): $(VLKN_OBJS) | $(LIB_DIR)
	# Recreate: ar rcs alone retains QEMU members from pre-split builds.
	rm -f $@
	ar rcs $@ $(VLKN_OBJS)

$(BUILD_DIR)/vlkn_dispatch.o: src/vlkn_dispatch.cpp include/internal/vlkn_dispatch.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/vlkn_backend.o: src/vlkn_backend.cpp include/internal/vlkn_backend.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/svga3_surface.o: src/svga3_surface.cpp include/internal/svga3_surface.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/svga3_context.o: src/svga3_context.cpp include/internal/svga3_context.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/svga3_fifo.o: src/svga3_fifo.cpp include/internal/svga3_device.h include/internal/svga3_dx.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/svga3_dx.o: src/svga3_dx.cpp include/internal/svga3_dx.h include/internal/svga3_device.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/svga3_dx_draw.o: src/svga3_dx_draw.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/svga3_dx_query.o: src/svga3_dx_query.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/svga3_dx_state.o: src/svga3_dx_state.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/svga3_dx_shader.o: src/svga3_dx_shader.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -isystem $(DXVK_DIR)/include -c $< -o $@

$(DXVK_DXBC_OBJS): $(BUILD_DIR)/dxvk_%.o: $(DXVK_DIR)/dxbc/%.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -isystem $(DXVK_DIR)/include -Wno-unused-parameter -c $< -o $@

$(DXVK_SPIRV_OBJS): $(BUILD_DIR)/dxvk_%.o: $(DXVK_DIR)/spirv/%.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -isystem $(DXVK_DIR)/include -Wno-unused-parameter -c $< -o $@

$(BUILD_DIR)/svga3_gb.o: src/svga3_gb.cpp include/internal/svga3_gb.h include/internal/svga3_device.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/svga3_device.o: src/svga3_device.cpp include/internal/svga3_device.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/svga3_shader_translator.o: src/svga3_shader_translator.cpp include/internal/svga3_shader_translator.h include/internal/svga3_spirv_builder.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/svga3_guest_mem.o: src/svga3_guest_mem.cpp include/internal/svga3_guest_mem.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/qemu_vmsvga.o: src/qemu_vmsvga.cpp include/qemu_vmsvga.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(BUILD_DIR)/qemu_adapter.o: src/adapter/qemu_adapter.cpp src/adapter/qemu_adapter.h include/qemu_vmsvga.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) -c $< -o $@

$(QEMU_ADAPTER_LIB): $(QEMU_ADAPTER_OBJS) | $(LIB_DIR)
	ar rcs $@ $(QEMU_ADAPTER_OBJS)

# SVGA3=VLKN Test Suite
$(VLKN_TEST_TARGET): tests/test_svga3_vlkn.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(REAL_VULKAN_TEST_TARGET): tests/test_real_vulkan.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(SHADER_TRANSLATION_TEST_TARGET): tests/test_shader_translation.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(TRANSLATOR_NOVULKAN_TEST_TARGET): tests/test_translator_novulkan.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(SHADER_TEST_TARGET): tests/test_shader_execution.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(GUEST_MEM_TEST_TARGET): tests/test_guest_memory.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(MALFORMED_INPUT_TEST_TARGET): tests/test_malformed_inputs.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(VERIFIED_RENDERING_TEST_TARGET): tests/test_verified_rendering.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(PRESENTATION_TEST_TARGET): tests/test_presentation.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(QEMU_TEST_TARGET): tests/test_qemu_integration.cpp $(BUILD_DIR)/guest_vmsvga_driver.o $(VLKN_LIB) $(QEMU_ADAPTER_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< $(BUILD_DIR)/guest_vmsvga_driver.o -L$(LIB_DIR) -lsvga3_qemu_adapter -lsvga3_vlkn -ldl -o $@

$(LIB_QEMU_SVGA3D): src/qemu_svga3d_preload.cpp $(VLKN_LIB) | $(LIB_DIR)
	$(CXX) $(CXXFLAGS) -shared -I. $(INCLUDES_VLKN) $< -L$(LIB_DIR) -Wl,--whole-archive -lsvga3_vlkn -Wl,--no-whole-archive -static-libstdc++ -static-libgcc -ldl -lpthread -o $@

test-real-vulkan: $(REAL_VULKAN_TEST_TARGET)
	./$(REAL_VULKAN_TEST_TARGET)

test-shader-translation: $(SHADER_TRANSLATION_TEST_TARGET)
	./$(SHADER_TRANSLATION_TEST_TARGET)

test-translator-novulkan: $(TRANSLATOR_NOVULKAN_TEST_TARGET)
	./$(TRANSLATOR_NOVULKAN_TEST_TARGET)

test-shader: $(SHADER_TEST_TARGET)
	./$(SHADER_TEST_TARGET)

test-guest-mem: $(GUEST_MEM_TEST_TARGET)
	./$(GUEST_MEM_TEST_TARGET)

test-verified-rendering: $(VERIFIED_RENDERING_TEST_TARGET)
	./$(VERIFIED_RENDERING_TEST_TARGET)

test-presentation: $(PRESENTATION_TEST_TARGET)
	./$(PRESENTATION_TEST_TARGET)

test-qemu: $(QEMU_TEST_TARGET)
	./$(QEMU_TEST_TARGET)

# External guest OpenGL tests; independent of the local Vulkan harness.
# Example: make test-piglit PIGLIT_ARGS="--ssh user@guest"
test-piglit:
	python3 scripts/run_piglit.py $(PIGLIT_ARGS)

# Tight feedback loop: build -> ICD-free translator suite -> lavapipe suites ->
# per-iteration summary. Stops on NEW regressions vs the previous iteration.
# Env: HARNESS_ICD (Vulkan ICD JSON), SPIRV_TOOLS_DIR (spirv-val/spirv-dis),
# HARNESS_TIMEOUT (per-suite seconds). Extra args via HARNESS_LOOP_ARGS, e.g.
#   make harness-loop HARNESS_LOOP_ARGS="--iterations 5 --fail-fast"
harness-loop:
	@chmod +x scripts/harness_loop.sh
	./scripts/harness_loop.sh $(HARNESS_LOOP_ARGS)

acceptance: build-tests
	@chmod +x scripts/run_acceptance_suite.sh
	./scripts/run_acceptance_suite.sh

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BIN_DIR):
	mkdir -p $(BIN_DIR)

$(LIB_DIR):
	mkdir -p $(LIB_DIR)

$(DATA_DIR):
	mkdir -p $(DATA_DIR)

test: $(BIN_DIR)/test_dx_pipeline_cache $(BIN_DIR)/test_resource_limits $(BIN_DIR)/test_atomic_commands $(BIN_DIR)/test_query_state $(BIN_DIR)/test_dx_queries $(BIN_DIR)/test_fifo_framing $(DX_TEST_TARGET) $(ORACLE_TARGET) $(VLKN_TEST_TARGET) $(BIN_DIR)/test_preload_fifo $(BIN_DIR)/test_preload_fence
	@echo "=== Running Oracle Reference Verification ==="
	./$(ORACLE_TARGET) --test
	@echo "\n=== Running SVGA3=VLKN Product Verification ==="
	./$(VLKN_TEST_TARGET)
	./$(BIN_DIR)/test_preload_fifo
	./$(BIN_DIR)/test_preload_fence
	./$(DX_TEST_TARGET)
	./$(BIN_DIR)/test_fifo_framing
	./$(BIN_DIR)/test_query_state
	./$(BIN_DIR)/test_dx_queries
	./$(BIN_DIR)/test_atomic_commands
	./$(BIN_DIR)/test_resource_limits
	./$(BIN_DIR)/test_dx_pipeline_cache

test-oracle: $(ORACLE_TARGET)
	./$(ORACLE_TARGET) --test

test-vlkn: $(VLKN_TEST_TARGET)
	./$(VLKN_TEST_TARGET)

dump: $(ORACLE_TARGET) | $(DATA_DIR)
	./$(ORACLE_TARGET) --dump-json $(DATA_DIR)/svga3d_reference.json
	./$(ORACLE_TARGET) --dump-header $(DATA_DIR)/svga3d_reference.h

clean:
	rm -rf $(BUILD_DIR) $(BIN_DIR) $(LIB_DIR)

# Track transitive headers to prevent stale objects after interface changes.
-include $(wildcard $(BUILD_DIR)/*.d)

$(BIN_DIR)/test_gb_objects: tests/test_gb_objects.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(BIN_DIR)/test_buffer_ordering: tests/test_buffer_ordering.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(DX_TEST_TARGET): tests/test_dx_path.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(BIN_DIR)/test_preload_fifo: tests/test_preload_fifo.cpp src/qemu_svga3d_preload.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

# Issue #11: the binary-patch lab adapter is a single-build lab tool. It is
# NOT part of the default build; build it explicitly for the designated VM
# only, and never configure it as a global LD_PRELOAD.
preload-lab: $(LIB_QEMU_SVGA3D)

# Separate outputs prevent a debug adapter/library from being reused when
# measuring release throughput. The ordinary lab target retains validation.
preload-lab-release:
	$(MAKE) BUILD_DIR=build/release BIN_DIR=bin/release LIB_DIR=lib/release CXXFLAGS="$(CXXFLAGS) -DNDEBUG" preload-lab

$(BIN_DIR)/test_preload_fence: tests/test_preload_fence.cpp src/qemu_svga3d_preload.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(BIN_DIR)/benchmark_presentation: tools/benchmark_presentation.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

.PHONY: benchmark-presentation
benchmark-presentation: $(BIN_DIR)/benchmark_presentation
	./$(BIN_DIR)/benchmark_presentation $(BENCHMARK_ITERATIONS)

$(BIN_DIR)/test_fifo_framing: tests/test_fifo_framing.cpp $(BUILD_DIR)/guest_vmsvga_driver.o $(VLKN_LIB) $(QEMU_ADAPTER_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< $(BUILD_DIR)/guest_vmsvga_driver.o -L$(LIB_DIR) -lsvga3_qemu_adapter -lsvga3_vlkn -ldl -o $@

$(BIN_DIR)/test_query_state: tests/test_query_state.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(BIN_DIR)/test_dx_queries: tests/test_dx_queries.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(BIN_DIR)/test_atomic_commands: tests/test_atomic_commands.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(BIN_DIR)/test_dx_pipeline_cache: tests/test_dx_pipeline_cache.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

$(BIN_DIR)/test_resource_limits: tests/test_resource_limits.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

# Public headers retain their relative Vulkan/protocol include paths.
PREFIX ?= /usr/local
.PHONY: install test-install
install: $(VLKN_LIB) $(QEMU_ADAPTER_LIB)
	install -d $(DESTDIR)$(PREFIX)/lib/pkgconfig $(DESTDIR)$(PREFIX)/include/svga3-vlkn/vmsvga
	install -m 644 $(VLKN_LIB) $(QEMU_ADAPTER_LIB) $(DESTDIR)$(PREFIX)/lib/
	install -m 644 include/svga3_vlkn.h include/qemu_vmsvga.h $(DESTDIR)$(PREFIX)/include/svga3-vlkn/
	install -m 644 shim/include/vmsvga/*.h $(DESTDIR)$(PREFIX)/include/svga3-vlkn/vmsvga/
	cp -R include/vulkan include/vk_video $(DESTDIR)$(PREFIX)/include/svga3-vlkn/
	sed 's|@PREFIX@|$(PREFIX)|g' pkgconfig/svga3-vlkn.pc.in > $(DESTDIR)$(PREFIX)/lib/pkgconfig/svga3-vlkn.pc

# Compile and link a C consumer using only the staged install and pkg-config.
test-install: $(VLKN_LIB) $(QEMU_ADAPTER_LIB)
	$(MAKE) install DESTDIR=$(CURDIR)/build/install-check PREFIX=/usr
	PKG_CONFIG_SYSROOT_DIR=$(CURDIR)/build/install-check PKG_CONFIG_LIBDIR=$(CURDIR)/build/install-check/usr/lib/pkgconfig $(CC) -Wall -Wextra examples/embed.c -o $(BUILD_DIR)/embed-check $$(PKG_CONFIG_SYSROOT_DIR=$(CURDIR)/build/install-check PKG_CONFIG_LIBDIR=$(CURDIR)/build/install-check/usr/lib/pkgconfig pkg-config --cflags --libs svga3-vlkn)
	./$(BUILD_DIR)/embed-check --mock

$(BUILD_DIR)/test_public_api.o: tests/test_public_api.c | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra $(INCLUDES_VLKN) -c $< -o $@
$(BIN_DIR)/test_public_api: $(BUILD_DIR)/test_public_api.o $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@
.PHONY: test-public-api
test-public-api: $(BIN_DIR)/test_public_api
	./$(BIN_DIR)/test_public_api
build-tests: $(BIN_DIR)/test_public_api
test: test-public-api

$(BIN_DIR)/test_submissions: tests/test_submissions.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@
build-tests: $(BIN_DIR)/test_submissions

$(BIN_DIR)/test_draw_submissions: tests/test_buffer_ordering.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) -DSVGA3_TEST_SUBMIT_DRAWS $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@
build-tests: $(BIN_DIR)/test_draw_submissions

$(BIN_DIR)/test_validation_check: tests/test_validation_check.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

.PHONY: test-validation-check
test-validation-check: $(BIN_DIR)/test_validation_check
	./$(BIN_DIR)/test_validation_check
	@./$(BIN_DIR)/test_validation_check warning; result=$$?; test $$result -eq 1
	@./$(BIN_DIR)/test_validation_check error; result=$$?; test $$result -eq 1

test: test-validation-check

$(BIN_DIR)/test_fifo_properties: tests/test_fifo_properties.cpp include/internal/svga3_fifo_framing.h | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -o $@

.PHONY: test-fifo-properties test-fifo-sanitize
test-fifo-properties: $(BIN_DIR)/test_fifo_properties
	./$(BIN_DIR)/test_fifo_properties

test-fifo-sanitize: | $(BIN_DIR)
	$(CXX) -std=c++17 -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(INCLUDES_VLKN) tests/test_fifo_properties.cpp -o $(BIN_DIR)/test_fifo_properties_sanitize
	./$(BIN_DIR)/test_fifo_properties_sanitize

test: test-fifo-properties

.PHONY: test-install-vulkan
test-install-vulkan: test-install
	SVGA3_VLKN_VALIDATE=1 ./$(BUILD_DIR)/embed-check

$(BIN_DIR)/test_volume_barriers: tests/test_volume_barriers.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

.PHONY: test-volume-barriers
test-volume-barriers: $(BIN_DIR)/test_volume_barriers
	./$(BIN_DIR)/test_volume_barriers

test: test-volume-barriers

$(BIN_DIR)/test_resize_churn: tests/test_resize_churn.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@
build-tests: $(BIN_DIR)/test_resize_churn

.PHONY: test-resize-churn
test-resize-churn: $(BIN_DIR)/test_resize_churn
	./$(BIN_DIR)/test_resize_churn

test: test-resize-churn

$(BIN_DIR)/test_dx_pixels: tests/test_dx_pixels.cpp $(VLKN_LIB) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES_VLKN) $< -L$(LIB_DIR) -lsvga3_vlkn -ldl -o $@

.PHONY: test-fast test-gpu test-visual test-performance test-vm test-soak test-all
test-fast: test-gate-python test
.PHONY: test-gate-python
test-gate-python:
	python3 -B -m unittest discover -s tests -p 'test_*.py'

# Avoid loading unrelated drivers on multi-ICD builders. Preserve explicit selections.
VISUAL_ICD := $(or $(HARNESS_ICD),$(firstword $(wildcard /usr/share/vulkan/icd.d/lvp_icd.$(shell uname -m).json /usr/share/vulkan/icd.d/lvp_icd.json)))
ifeq ($(strip $(VK_DRIVER_FILES)$(VK_ICD_FILENAMES)),)
ifneq ($(VISUAL_ICD),)
test-visual: private export VK_ICD_FILENAMES := $(VISUAL_ICD)
endif
endif
test-visual: $(BIN_DIR)/test_dx_pixels $(VERIFIED_RENDERING_TEST_TARGET)
	./$(BIN_DIR)/test_dx_pixels
	./$(VERIFIED_RENDERING_TEST_TARGET)

SOAK_ITERATIONS ?= 10
test-gpu test-soak: build-tests
	VK_LAYER_VALIDATE_SYNC=1 bash scripts/harness_loop.sh --skip-build --iterations $(if $(filter test-soak,$@),$(SOAK_ITERATIONS),1)

test-performance: $(BIN_DIR)/benchmark_presentation
	python3 -B scripts/graphics/presentation_report.py ./$(BIN_DIR)/benchmark_presentation $(if $(BASELINE),--baseline "$(BASELINE)")

test-vm:
	@test -n "$(VM_BASE)" -a -n "$(GUEST_HOOK)" || { echo 'Set VM_BASE and GUEST_HOOK (see docs/pr-graphics-gate.md)'; exit 2; }
	python3 -B scripts/run_pr_graphics_gate.py --base "$(VM_BASE)" --candidate . --guest-hook "$(GUEST_HOOK)" --output "artifacts/vm-$$(date +%s%N)"

test-all:
	$(MAKE) test-fast
	$(MAKE) test-gpu
	$(MAKE) test-performance
	$(MAKE) test-soak
	$(MAKE) test-vm

LOCAL_QEMU_DIR ?= $(CURDIR)/artifacts/local-qemu
.PHONY: build-linux-guest test-vm-local benchmark-vm
build-linux-guest:
	bash integrations/qemu/linux-smoke/build-guest.sh "$(LOCAL_QEMU_DIR)/linux"

test-vm-local:
	python3 -B integrations/qemu/linux-smoke/run.py "$(LOCAL_QEMU_DIR)/qemu-build/qemu-system-x86_64" "$(LOCAL_QEMU_DIR)/linux" $(VM_ARGS)

BENCHMARK_ROUNDS ?= 3
benchmark-vm:
	$(MAKE) test-vm-local VM_ARGS="--benchmark $(BENCHMARK_ROUNDS)"
