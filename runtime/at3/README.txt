ATRAC3plus decoder (the sound of the PSP's PMF movies).

These files are PPSSPP's ext/at3_standalone (https://github.com/hrydgard/ppsspp), the ATRAC3+
decoder from FFmpeg made standalone, taken unchanged at PPSSPP commit
08272e677e087296ee07a8ad463bc26e97a90c6b.
Copyright (c) 2010-2013 Maxim Poliakovski and the FFmpeg and PPSSPP authors.
They are under the GNU Lesser General Public License 2.1 or later: see COPYING.LGPLv2.1.

bridge.cpp (plain C names for mpeg.c) and shim/ (three small stand-ins for PPSSPP headers the files include (logging, aligned
memory, CPU type)) were written for this port.
