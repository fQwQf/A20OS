#include "core/string.h"
#include "mm/mm.h"

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

int strcmp(const char *s1, const char *s2) {
    while (*s1 && *s1 == *s2) { s1++; s2++; }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

int strncmp(const char *s1, const char *s2, size_t n) {
    while (n && *s1 && *s1 == *s2) { s1++; s2++; n--; }
    if (!n) return 0;
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)); return r; }

char *strncpy(char *d, const char *s, size_t n) {
    size_t i;
    for (i = 0; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = '\0';
    return d;
}

char *strcat(char *d, const char *s) { char *r = d; while (*d) d++; while ((*d++ = *s++)); return r; }

char *strchr(const char *s, int c) { while (*s) { if (*s == (char)c) return (char*)s; s++; } return NULL; }

char *strrchr(const char *s, int c) {
    const char *last = NULL;
    while (*s) { if (*s == (char)c) last = s; s++; }
    return (char *)last;
}

char *strstr(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return (char *)haystack;
    while (*haystack) {
        if (*haystack == *needle && strncmp(haystack, needle, nlen) == 0)
            return (char *)haystack;
        haystack++;
    }
    return NULL;
}

char *strtok_r(char *str, const char *delim, char **saveptr) {
    if (!saveptr) return NULL;
    if (!str) str = *saveptr;
    if (!str) return NULL;
    while (*str && strchr(delim, *str)) str++;
    if (!*str) { *saveptr = NULL; return NULL; }
    char *tok = str;
    while (*str && !strchr(delim, *str)) str++;
    if (*str) { *str = '\0'; *saveptr = str + 1; }
    else *saveptr = NULL;
    return tok;
}

int memcmp(const void *s1, const void *s2, size_t n) {
    const unsigned char *a = s1, *b = s2;
    while (n--) { if (*a != *b) return *a - *b; a++; b++; }
    return 0;
}

void *memset(void *s, int c, size_t n) {
    unsigned char *p = s;
    unsigned char v = (unsigned char)c;
    /* Word-fill the bulk (8 bytes at a time) */
    while (n >= 8 && ((uintptr_t)p & 7)) {
        *p++ = v;
        n--;
    }
    if (n >= 8) {
        uint64_t w = v;
        w |= w << 8;  w |= w << 16; w |= w << 32;
        uint64_t *wp = (uint64_t *)p;
        while (n >= 64) {
            wp[0] = w; wp[1] = w; wp[2] = w; wp[3] = w;
            wp[4] = w; wp[5] = w; wp[6] = w; wp[7] = w;
            wp += 8; n -= 64;
        }
        while (n >= 8) { *wp++ = w; n -= 8; }
        p = (unsigned char *)wp;
    }
    while (n--) *p++ = v;
    return s;
}

void *memcpy(void *d, const void *s, size_t n) {
    unsigned char *dp = d; const unsigned char *sp = s;
#ifdef CONFIG_X86_64
    /* Page copies and file I/O frequently have different source and
     * destination alignments. REP handles both without a bytewise C loop. */
    if (n >= 256) {
        __asm__ volatile("cld; rep movsb" : "+D"(dp), "+S"(sp), "+c"(n)
                         : : "memory", "cc");
        return d;
    }
#endif
    typedef uint64_t copy_word_t __attribute__((__may_alias__));
#ifdef CONFIG_RISCV64
    if (n >= 32) {
        while ((uintptr_t)dp & 7) {
            *dp++ = *sp++;
            n--;
        }
    }
    if (n >= 24 && !((uintptr_t)dp & 7) && ((uintptr_t)sp & 7)) {
        /* Start with one bytewise word so an aligned load can never read
         * before the source. The upper load must also fit entirely in
         * the source, including on machines that trap on unaligned access. */
        for (unsigned i = 0; i < 8; i++)
            *dp++ = *sp++;
        n -= 8;
        unsigned offset = (uintptr_t)sp & 7;
        unsigned shift = offset * 8;
        const copy_word_t *words = (const copy_word_t *)((uintptr_t)sp & ~(uintptr_t)7);
        uint64_t low = *words++;
        while (n >= 16 - offset) {
            uint64_t high = *words++;
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            *(copy_word_t *)dp = (low >> shift) | (high << (64 - shift));
#else
            *(copy_word_t *)dp = (low << shift) | (high >> (64 - shift));
#endif
            low = high;
            dp += 8;
            sp += 8;
            n -= 8;
        }
    }
#endif
    if (n >= 8 && !((uintptr_t)dp & 7) && !((uintptr_t)sp & 7)) {
        copy_word_t *dw = (copy_word_t *)dp;
        const copy_word_t *sw = (const copy_word_t *)sp;
        while (n >= 64) {
            dw[0] = sw[0]; dw[1] = sw[1]; dw[2] = sw[2]; dw[3] = sw[3];
            dw[4] = sw[4]; dw[5] = sw[5]; dw[6] = sw[6]; dw[7] = sw[7];
            /* A direct mapping may end at UINTPTR_MAX on ILP32. Do not
             * form a wrapped one-past pointer after the final transfer. */
            if (n == 64) return d;
            dw += 8; sw += 8; n -= 64;
        }
        while (n >= 8) {
            *dw = *sw;
            if (n == 8) return d;
            dw++; sw++; n -= 8;
        }
        dp = (unsigned char *)dw; sp = (const unsigned char *)sw;
    }
    while (n > 1) { *dp++ = *sp++; n--; }
    if (n) *dp = *sp;
    return d;
}

void *memmove(void *d, const void *s, size_t n) {
    unsigned char *dp = d;
    const unsigned char *sp = s;
    if (dp == sp || n == 0)
        return d;
    /* Forward overlap is exactly memcpy's contract when dest < src.  memcpy
     * already has a 64-bit path; a byte loop here made fbcon's per-line
     * scroll of a 1280x800 scanout (about 4 MiB) visibly slow on real
     * hardware. */
    if (dp < sp)
        return memcpy(d, s, n);
    if (n >= 8 && !((uintptr_t)dp & 7) && !((uintptr_t)sp & 7)) {
        dp += n;
        sp += n;
        while (n >= 8) {
            dp -= 8;
            sp -= 8;
            *(uint64_t *)dp = *(const uint64_t *)sp;
            n -= 8;
        }
        while (n--)
            *--dp = *--sp;
        return d;
    }
    dp += n;
    sp += n;
    while (n--)
        *--dp = *--sp;
    return d;
}

void *memchr(const void *s, int c, size_t n) {
    const unsigned char *p = s;
    while (n--) { if (*p == (unsigned char)c) return (void*)p; p++; }
    return NULL;
}

int atoi(const char *s) {
    int r = 0, sign = 1;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { sign = -1; s++; } else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') r = r * 10 + (*s++ - '0');
    return sign * r;
}

long atol(const char *s) {
    long r = 0; int sign = 1;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { sign = -1; s++; } else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') r = r * 10 + (*s++ - '0');
    return sign * r;
}

int strcasecmp(const char *s1, const char *s2) {
    while (*s1 && *s2) {
        int c1 = *s1, c2 = *s2;
        if (c1 >= 'A' && c1 <= 'Z') c1 += 32;
        if (c2 >= 'A' && c2 <= 'Z') c2 += 32;
        if (c1 != c2) return c1 - c2;
        s1++; s2++;
    }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

char *strdup(const char *s) {
    size_t len = strlen(s) + 1;
    char *d = kmalloc(len);
    if (d) memcpy(d, s, len);
    return d;
}
