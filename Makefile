# ╔══════════════════════════════════════════════════════════╗
# ║  Chrono Rift — Makefile                                  ║
# ║  Syed Ahmed Haroon (24i-0772) · Rafia Ali (24i-0722)    ║
# ╚══════════════════════════════════════════════════════════╝

CXX      = g++
CXXFLAGS = -Wall -Wextra -std=c++17 -pthread
SFML_GFX = -lsfml-graphics -lsfml-window -lsfml-system
SFML_ALL = $(SFML_GFX) -lsfml-audio -lsfml-network
RT       = -lrt

.PHONY: all clean

all: menuu arbiterr game_uii aspp

# ── SFML main menu (NO audio — Docker has no audio device) ──────────
menuu: menu.cpp
	$(CXX) $(CXXFLAGS) menu.cpp -o menuu $(SFML_GFX) $(RT)

# ── Arbiter (central game authority) ────────────────────────────────
arbiterr: arbiter/arbiter.cpp
	$(CXX) $(CXXFLAGS) arbiter/arbiter.cpp -o arbiterr $(SFML_ALL) $(RT)

# ── Full SFML Game UI  (replaces old terminal hipp) ─────────────────
#    This is the new Human Interfacing Process: all player interaction
#    is via the SFML window.  arbiter execs ./game_uii by default.
game_uii: hip/game_ui.cpp
	$(CXX) $(CXXFLAGS) hip/game_ui.cpp -o game_uii $(SFML_GFX) $(RT)

# ── Automated Strategic Process (enemies, unchanged) ────────────────
aspp: asp/asp.cpp
	$(CXX) $(CXXFLAGS) asp/asp.cpp -o aspp $(SFML_ALL) $(RT)

clean:
	rm -f menuu arbiterr game_uii aspp
