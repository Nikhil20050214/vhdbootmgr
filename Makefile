# ============================================================================
# vhdbootmgr Makefile (MinGW-w64 / g++ incremental build)
#
# Usage (Command Prompt / MSYS2 / Git Bash):
#   mingw32-make -j4          Build standalone build/vhdbootmgr.exe (Release)
#   mingw32-make strict -j4   Build with extra warnings & static analyzer
#   mingw32-make test         Build and run non-elevated unit tests
#   mingw32-make clean        Remove build/ directory
# ============================================================================

CXX      ?= g++
WINDRES  ?= windres

BUILD_DIR   := build
OBJ_DIR     := $(BUILD_DIR)/obj
TARGET      := $(BUILD_DIR)/vhdbootmgr.exe
TEST_TARGET := $(BUILD_DIR)/vhdbootmgr_tests.exe

CXXFLAGS ?= -std=c++17 -O2 -DNDEBUG -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -Isrc \
            -Wall -Wextra -Werror -Wpedantic
DEPFLAGS  = -MMD -MP
LDFLAGS  ?= -static -static-libgcc -static-libstdc++ -municode
LDLIBS   := -lkernel32 -luser32 -ladvapi32 -lvirtdisk -luuid -lversion

STRICT_FLAGS := -Wshadow -Wconversion -Wsign-conversion \
                -Wnull-dereference -Wformat=2 -fanalyzer -Wno-analyzer-use-of-uninitialized-value \
                -Wuninitialized -Wundef -Wlogical-op -Wduplicated-cond -Wduplicated-branches \
                -Wrestrict -Wimplicit-fallthrough -Woverloaded-virtual -Wnon-virtual-dtor \
                -Wredundant-decls -Wunused

CORE_SRCS := \
	src/core/logger.cpp \
	src/core/proc.cpp \
	src/core/sysinfo.cpp \
	src/core/utils.cpp \
	src/core/validator.cpp \
	src/disk/disk_mgr.cpp \
	src/vhdx/vhdx_mgr.cpp \
	src/bcd/bcd_mgr.cpp \
	src/os/dism_mgr.cpp \
	src/os/reg_off.cpp \
	src/os/unattend.cpp \
	src/ui/console.cpp \
	src/ui/menus.cpp \
	src/ui/screens/screen_vhdx.cpp \
	src/ui/screens/screen_iso.cpp \
	src/ui/screens/screen_customizer.cpp \
	src/ui/screens/screen_bcd.cpp \
	src/ui/screens/screen_disk.cpp \
	src/ui/screens/screen_diag.cpp

SRCS      := src/main.cpp $(CORE_SRCS)
OBJS      := $(patsubst src/%.cpp,$(OBJ_DIR)/%.o,$(SRCS))
CORE_OBJS := $(patsubst src/%.cpp,$(OBJ_DIR)/%.o,$(CORE_SRCS))
TEST_OBJ  := $(OBJ_DIR)/tests/unit_tests.o
DEPS      := $(OBJS:.o=.d) $(TEST_OBJ:.o=.d)
RES       := $(BUILD_DIR)/app.res

ifeq ($(OS),Windows_NT)
ifeq ($(filter /%,$(CURDIR)),)
	SHELL   := cmd.exe
	MKDIR_P  = mkdir "$(subst /,\,$(1))" 2>nul || ver >nul
	RM_DIR   = if exist "$(subst /,\,$(1))" rmdir /s /q "$(subst /,\,$(1))"
else
	MKDIR_P  = mkdir -p "$(1)"
	RM_DIR   = rm -rf "$(1)"
endif
else
	MKDIR_P  = mkdir -p "$(1)"
	RM_DIR   = rm -rf "$(1)"
endif

.PHONY: all strict test clean

all: $(TARGET)

strict: CXXFLAGS += $(STRICT_FLAGS)
strict: $(TARGET)

test: $(TEST_TARGET)
	./$(TEST_TARGET)

$(TARGET): $(OBJS) $(RES)
	@$(call MKDIR_P,$(@D))
	$(CXX) $(OBJS) $(RES) -o $@ $(LDFLAGS) $(LDLIBS)
	@echo [SUCCESS] Built $@

$(TEST_TARGET): $(CORE_OBJS) $(TEST_OBJ)
	@$(call MKDIR_P,$(@D))
	$(CXX) $(CORE_OBJS) $(TEST_OBJ) -o $@ $(LDFLAGS) $(LDLIBS)
	@echo [SUCCESS] Built $@

$(OBJ_DIR)/%.o: src/%.cpp
	@$(call MKDIR_P,$(@D))
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(TEST_OBJ): tests/unit_tests.cpp
	@$(call MKDIR_P,$(@D))
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(RES): resources/app.rc resources/app.manifest
	@$(call MKDIR_P,$(@D))
	$(WINDRES) -I resources resources/app.rc -O coff -o $@

clean:
	@$(call RM_DIR,$(BUILD_DIR))
	@echo Cleaned $(BUILD_DIR).

-include $(DEPS)
