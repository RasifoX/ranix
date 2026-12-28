/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/cmdline.h>
#include <kernel/lib/string.h>
#include <kernel/config.h>
#include <kernel/kprintf.h>

static char _cmdline[CMDLINE_MAX];
static uint8_t asked[CMDLINE_MAX];   /* 1 where a word starts that the kernel asked for: it is not init's */

void cmdline_init(const char *str)
{
    if (!str) { _cmdline[0] = '\0'; return; }
    size_t n = strlen(str);
    if (n >= CMDLINE_MAX) {
        kprintf(KERN_WARN "cmdline: %lu bytes, only the first %d are used\n", (unsigned long)n, CMDLINE_MAX - 1);
        n = CMDLINE_MAX - 1;
    }
    memcpy(_cmdline, str, n);
    _cmdline[n] = '\0';
}

const char *cmdline_str(void) { return _cmdline; }

/* Walk space-separated tokens in cmdline, match "key" or "key=value". */
const char *cmdline_get(const char *key, char *buf, size_t bufsz)
{
    if (!key || !bufsz) return NULL;
    size_t klen = strlen(key);
    const char *p = _cmdline, *found = NULL;
    int valued = 0;

    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;

        const char *tok = p;
        while (*p && *p != ' ') p++;
        size_t tlen = (size_t)(p - tok);
        if (tlen == 2 && memcmp(tok, "--", 2) == 0) break;   /* what follows is init's */

        if (tlen >= klen && memcmp(tok, key, klen) == 0) {
            if (tok[klen] != '=' && tok[klen] != '\0' && tok[klen] != ' ') continue;
            asked[tok - _cmdline] = 1;
            found = buf;             /* the last one counts, as on Linux: what is added at the end of a line */
            if (tok[klen] == '=') {
                /* key=value */
                const char *val = tok + klen + 1;
                size_t vlen = tlen - klen - 1;
                if (vlen >= bufsz) vlen = bufsz - 1;
                memcpy(buf, val, vlen);
                buf[vlen] = '\0';
                valued = 1;
            } else if (!valued) {
                buf[0] = '\0';       /* bare flag; after key=value it changes nothing */
            }
        }
    }
    return found;
}
EXPORT(cmdline_get);

/* Where the last init= or rdinit= stands: a word without '=' before it was for the
 * program that would have run without it. */
static const char *init_named(void)
{
    const char *last = _cmdline;
    for (const char *p = _cmdline; *p; ) {
        while (*p == ' ') p++;
        const char *tok = p;
        while (*p && *p != ' ') p++;
        if (p - tok == 2 && memcmp(tok, "--", 2) == 0) break;
        if ((p - tok >= 5 && memcmp(tok, "init=", 5) == 0) || (p - tok >= 7 && memcmp(tok, "rdinit=", 7) == 0)) last = tok;
    }
    return last;
}

/* The words for init, as on Linux: those the kernel did not ask for and that name no
 * module's option (a dot before the '='), and all after "--". *at starts NULL. Returns
 * the next one, not ended by a NUL, or NULL. *env: KEY=value, for the environment. */
const char *cmdline_for_init(const char **at, size_t *len, int *env)
{
    static const char *rest;
    const char *p = *at;
    if (!p) { p = _cmdline; rest = NULL; }
    for (;;) {
        while (*p == ' ') p++;
        if (!*p) return NULL;
        const char *tok = p;
        int eq = 0, dot = 0;
        for (; *p && *p != ' '; p++) {
            if (*p == '=') eq = 1;
            else if (*p == '.' && !eq) dot = 1;
        }
        *len = (size_t)(p - tok);
        *at = p;
        if (rest) { *env = 0; return tok; }
        if (*len == 2 && memcmp(tok, "--", 2) == 0) { rest = tok; continue; }
        if (dot || asked[tok - _cmdline] || (!eq && tok < init_named())) continue;
        *env = eq;
        return tok;
    }
}

int cmdline_has(const char *flag)
{
    char tmp[2];
    return cmdline_get(flag, tmp, sizeof(tmp)) != NULL;
}
EXPORT(cmdline_has);
