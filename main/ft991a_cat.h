#pragma once

// Yaesu FT-991A CAT helpers. The radio's built-in USB carries a CP2105 dual
// UART (10c4:ea70; Enhanced port = CAT) and a TI PCM2903B audio codec
// (08bb:29b3) - no DE-19/DigiRig in this path. CAT is ASCII, semicolon
// terminated, 38400 8N2 (menu 031 CAT RATE). ID; answers ID0670;.

#include <cstdint>

namespace ft991a {

// Internal mode representation across DigiBridge is the K3 MD digit:
// 1=LSB 2=USB 3=CW 4=FM 5=AM 6=DATA(U-D) 7=CW-R 9=DATA-R(L-D).
// FT-991A MD0<char> codes: 1=LSB 2=USB 3=CW-U 4=FM 5=AM 6=RTTY-L 7=CW-L
// 8=DATA-L 9=RTTY-U A=DATA-FM B=FM-N C=DATA-U D=AM-N E=PSK F=DATA-FM-N.
inline unsigned cat_to_k3_mode(char code)
{
    switch (code) {
    case '1': return 1;
    case '2': return 2;
    case '3': return 3;
    case '4': return 4;
    case '5': return 5;
    case '6': return 9;   // RTTY-L
    case '7': return 7;   // CW-L
    case '8': return 9;   // DATA-L
    case '9': return 6;   // RTTY-U
    case 'A': return 4;   // DATA-FM
    case 'B': return 4;   // FM-N
    case 'C': return 6;   // DATA-U
    case 'D': return 5;   // AM-N
    case 'E': return 6;   // PSK (USB data)
    case 'F': return 4;   // DATA-FM-N
    default: return 0;
    }
}

inline char k3_mode_to_cat(unsigned k3_mode)
{
    switch (k3_mode) {
    case 1: return '1';
    case 2: return '2';
    case 3: return '3';
    case 4: return '4';
    case 5: return '5';
    case 6: return 'C';  // DATA-U
    case 7: return '7';  // CW-L
    case 9: return '8';  // DATA-L
    default: return '\0';
    }
}

}  // namespace ft991a
