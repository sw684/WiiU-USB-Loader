#include "search.h"

#include <string.h>

enum { NAME_MAX_LEN = 256 };

// The letter under the accent, for U+00C0 to U+017F. 0: dropped.
static char unaccented(unsigned c) {
    static const char latin1[] = "aaaaaaaceeeeiiiidnooooo ouuuuyts" // C0-DF
                                 "aaaaaaaceeeeiiiidnooooo ouuuuyty"; // E0-FF
    static const char extended[] = "aaaaaaccccccccddddeeeeeeeeeegggggggghhhhiiiiiiiiiiiijjkkklllllllllln" // 100-143
                                   "nnnnnnnnoooooooorrrrrrssssssssttttttuuuuuuuuuuuuwwyyyzzzzzzs"; // 144-17F
    if (c >= 0xC0 && c <= 0xFF) return latin1[c - 0xC0];
    if (c >= 0x100 && c <= 0x17F) return extended[c - 0x100];
    return 0;
}

void searchPlain(const char *name, char *out, size_t size) {
    const unsigned char *p = (const unsigned char *) name;
    size_t n  = 0;
    int space = 0;
    while (*p && n + 2 < size) {
        unsigned c = *p++;
        char ch    = ' ';
        if (c >= 0x80) { // UTF-8
            int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
            c &= 0x3F >> more;
            while (more-- && (*p & 0xC0) == 0x80) c = c << 6 | (*p++ & 0x3F);
            if (c == 0xA0 || (c >= 0x2010 && c <= 0x2015) || c == 0x3000) ch = ' '; // spaces and dashes
            else ch = unaccented(c);
        } else if (c >= 'A' && c <= 'Z') ch = c + 32;
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ch = c;
        else if (c == '\'' || c == '.') ch = 0;
        if (!ch) continue;
        if (ch == ' ') { space = n > 0; continue; }
        if (space) out[n++] = ' ';
        space    = 0;
        out[n++] = ch;
    }
    out[n] = 0;
}

// Whether the letters of typed, whatever its spaces, begin at a word of name and go on across its spaces:
// "pacman" and "pac man" both find "pac man" and "pacman"
static int runsFrom(const char *name, const char *typed) {
    for (;;) {
        while (*typed == ' ') typed++;
        while (*name == ' ') name++;
        if (!*typed) return 1;
        if (*name++ != *typed++) return 0;
    }
}

int searchRank(const char *name, const char *typed) {
    if (!*typed) return -1;
    if (runsFrom(name, typed)) return 0;
    for (const char *p = name; (p = strchr(p, ' ')); )
        if (runsFrom(++p, typed)) return 1;
    int rank = 1;
    while (*typed) { // every word, in any order
        char word[NAME_MAX_LEN];
        size_t n = strcspn(typed, " ");
        if (n >= sizeof word) return -1;
        memcpy(word, typed, n);
        word[n] = 0;
        typed += n + (typed[n] == ' ');
        const char *at = name;
        int inside = 0;
        while ((at = strstr(at, word)) && at != name && at[-1] != ' ') { inside = 1; at++; }
        if (at) continue;
        if (!inside || n < 2) return -1; // one letter inside a word says nothing
        rank = 2;
    }
    return rank;
}
