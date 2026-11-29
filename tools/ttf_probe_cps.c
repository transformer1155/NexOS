#include <stdio.h>
#include <stdlib.h>
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
int main(void) {
    FILE* f = fopen("sfs_files/msyh.ttf", "rb");
    if (!f) { puts("no font"); return 1; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char* b = malloc((size_t)n);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { puts("short read"); return 1; }
    fclose(f);
    stbtt_fontinfo info;
    if (!stbtt_InitFont(&info, b, 0)) { puts("init failed"); return 1; }
    static const unsigned cps[] = {
        0x41,0x61,0x5A,0x30,0x39,0x00E4,0x4E2D,0x6587,
        0x8BA1,0x7B97,0xFF0F,0x25B6,0x002F,0xFF1A,0x5F00,0x5173
    };
    for (unsigned i = 0; i < sizeof(cps)/sizeof(cps[0]); i++)
        printf("U+%04X glyph=%d\n", cps[i], stbtt_FindGlyphIndex(&info, (int)cps[i]));
    return 0;
}
