#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config/config.h"

struct kvs_config g_cfg = {
    .mempool_size       = KVS_DEFAULT_MEMPOOL_SIZE,
    .mempool_block_size = KVS_DEFAULT_MEMPOOL_BLOCK_SIZE,
};

// one entry per setting the file may contain; to add a setting, add a field and a row
struct kvs_setting {
    const char *name;
    size_t     *field;
    size_t      min;
    size_t      max;
};

static struct kvs_setting settings[] = {
    // a block must hold the free-list next pointer
    {"mempool-size",       &g_cfg.mempool_size,       sizeof(char *), (size_t)4 << 30},
    {"mempool-block-size", &g_cfg.mempool_block_size, sizeof(char *), (size_t)1 << 20},
};

// "10240", "10k", "1m", "1g" -> bytes. 0 if invalid
static size_t parse_size(const char *s) {
    char *end = NULL;
    errno     = 0;
    long long n = strtoll(s, &end, 10);
    if (errno != 0 || end == s || n <= 0) {
        return 0;
    }

    int shift = 0;
    if (*end == 'k' || *end == 'K') {
        shift = 10;
        end++;
    } else if (*end == 'm' || *end == 'M') {
        shift = 20;
        end++;
    } else if (*end == 'g' || *end == 'G') {
        shift = 30;
        end++;
    }
    if (*end != '\0' || n > (1LL << (40 - shift))) { // anything past 1 TB is a typo
        return 0;
    }
    return (size_t)n << shift;
}

static void set_defaults(void) {
    g_cfg.mempool_size       = KVS_DEFAULT_MEMPOOL_SIZE;
    g_cfg.mempool_block_size = KVS_DEFAULT_MEMPOOL_BLOCK_SIZE;
}

// rules that involve more than one setting
static int check(const char *path) {
    if (g_cfg.mempool_block_size > g_cfg.mempool_size) {
        fprintf(stderr, "config: %s: mempool-block-size (%zu) is bigger than mempool-size (%zu)\n",
                path, g_cfg.mempool_block_size, g_cfg.mempool_size);
        return -1;
    }
    return 0;
}

int kvs_config_load(const char *path, int must_exist) {
    set_defaults();

    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        if (errno == ENOENT && !must_exist) {
            return 0; // no config file: defaults
        }
        fprintf(stderr, "config: cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }

    char line[256];
    int  lineno = 0;
    int  ret    = 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        lineno++;

        char name[64], value[64], extra[2];
        int  n = sscanf(line, " %63s %63s %1s", name, value, extra);
        if (n <= 0 || name[0] == '#') {
            continue; // blank line or comment
        }
        if (n != 2) {
            fprintf(stderr, "config: %s:%d: expected \"name value\"\n", path, lineno);
            ret = -1;
            break;
        }

        struct kvs_setting *s = NULL;
        for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
            if (strcmp(name, settings[i].name) == 0) {
                s = &settings[i];
                break;
            }
        }
        if (s == NULL) {
            fprintf(stderr, "config: %s:%d: unknown setting '%s'\n", path, lineno, name);
            ret = -1;
            break;
        }

        size_t size = parse_size(value);
        if (size < s->min || size > s->max) {
            fprintf(stderr, "config: %s:%d: bad %s '%s' (want %zu..%zu bytes, k/m/g suffix allowed)\n",
                    path, lineno, name, value, s->min, s->max);
            ret = -1;
            break;
        }
        *s->field = size;
    }
    fclose(fp);

    if (ret == 0) {
        ret = check(path);
    }
    return ret;
}
