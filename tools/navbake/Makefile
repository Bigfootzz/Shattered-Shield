# navbake: offline Recast bake for Shattered Shield maps.
# Usage: ./navbake <map.ogz> <map.cfg> <out.nav> <overlay-dir> [slope climb radius minRegionArea x0 y0 x1 y1 height]
# rpg_01 standard: ./navbake ../../packages/base/rpg_01.ogz ../../packages/base/rpg_01.cfg ../../packages/base/rpg_01.nav . 55 10 4 1024 800 1600 3400 3950 16
# rpg_01 giant:    ./navbake ../../packages/base/rpg_01.ogz ../../packages/base/rpg_01.cfg ../../packages/base/rpg_01_giant.nav . 55 10 15 1024 800 1600 3400 3950 32
CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Irecast/Include -I../../src/rpg/detour/Include
SRC = navbake.cpp $(wildcard recast/Source/*.cpp) $(wildcard ../../src/rpg/detour/Source/*.cpp)
navbake: $(SRC)
	$(CXX) $(CXXFLAGS) -o $@ $(SRC) -lz -lm
clean:
	rm -f navbake

# Windows build for Ed's PC (editor looks for tools/navbake/navbake.exe).
# Needs llvm-mingw on PATH and the workspace win-deps zlib (static, so the
# exe only depends on Windows system DLLs). Built 2026-12-17.
WINDEPS ?= $(HOME)/workspace/revelade/win-deps/prefix
navbake.exe: $(SRC)
	x86_64-w64-mingw32-g++ -O2 -std=c++17 -Irecast/Include -I../../src/rpg/detour/Include -I$(WINDEPS)/include -o $@ $(SRC) $(WINDEPS)/lib/libzlibstatic.a -static -lm
