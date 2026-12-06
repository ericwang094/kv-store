#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config/config.h"

struct kvs_config g_cfg; // filled by kvs_config_load

// one entry per setting the file may contain; to add a setting, add a field to
// struct kvs_pool_config and a row here
struct kvs_setting {
    const char *name;
    size_t      offset; // of the field in struct kvs_pool_config
    size_t      min;
    size_t      max;
};

static const struct kvs_setting settings[] = {
    // a block must hold the free-list next pointer
    {"mempool-size",       offsetof(struct kvs_pool_config, mempool_size),       sizeof(char *), (size_t)4 << 30},
    {"mempool-block-size", offsetof(struct kvs_pool_config, mempool_block_size), sizeof(char *), (size_t)1 << 20},
};

#define SETTING_COUNT (sizeof(settings) / sizeof(settings[0]))

// values without an engine prefix, and which "<engine>.<setting>" lines override them
static struct kvs_pool_config defaults;
static int                    overridden[KVS_ENGINE_END][SETTING_COUNT];

static const char *persist_names[KVS_PERSIST_END] = {
    [KVS_PERSIST_SNAPSHOT] = "snapshot",
    [KVS_PERSIST_AOF]      = "aof",
};

const char *kvs_persist_name(int mode) {
    return (mode >= KVS_PERSIST_START && mode < KVS_PERSIST_END) ? persist_names[mode] : NULL;
}

static size_t *field_of(struct kvs_pool_config *pc, const struct kvs_setting *s) {
    return (size_t *)((char *)pc + s->offset);
}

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
    defaults.mempool_size       = KVS_DEFAULT_MEMPOOL_SIZE;
    defaults.mempool_block_size = KVS_DEFAULT_MEMPOOL_BLOCK_SIZE;
    g_cfg.persistence           = KVS_DEFAULT_PERSISTENCE;
    memset(overridden, 0, sizeof(overridden));
}

// every engine takes the default for each setting its own lines did not set
static void resolve(void) {
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        for (size_t i = 0; i < SETTING_COUNT; i++) {
            if (!overridden[eng][i]) {
                *field_of(&g_cfg.pool[eng], &settings[i]) = *field_of(&defaults, &settings[i]);
            }
        }
    }
}

// rules that involve more than one setting
static int check(const char *path) {
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        const struct kvs_pool_config *pc = &g_cfg.pool[eng];
        if (pc->mempool_block_size > pc->mempool_size) {
            fprintf(stderr, "config: %s: %s mempool-block-size (%zu) is bigger than its mempool-size (%zu)\n",
                    path, kvs_engine_name(eng), pc->mempool_block_size, pc->mempool_size);
            return -1;
        }
    }
    return 0;
}

// "hash" -> KVS_ENGINE_HASH; -1 if no engine has that name
static int engine_by_name(const char *name) {
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        if (strcmp(name, kvs_engine_name(eng)) == 0) {
            return eng;
        }
    }
    return -1;
}

// "persistence <mode>": one value for the whole server. 0 ok, -1 on error (message printed)
static int apply_persistence(const char *path, int lineno, const char *value) {
    for (int mode = KVS_PERSIST_START; mode < KVS_PERSIST_END; mode++) {
        if (strcmp(value, persist_names[mode]) == 0) {
            g_cfg.persistence = mode;
            return 0;
        }
    }
    fprintf(stderr, "config: %s:%d: bad persistence '%s' (want snapshot or aof)\n", path, lineno, value);
    return -1;
}

// apply one "name value" line. 0 ok, -1 on error (message printed)
static int apply_line(const char *path, int lineno, char *name, const char *value) {
    if (strcmp(name, "persistence") == 0) {
        return apply_persistence(path, lineno, value);
    }

    // "<engine>.<setting>" or a plain "<setting>" (engine -1: the default for all)
    int   eng     = -1;
    char *setting = name;
    char *dot     = strchr(name, '.');
    if (dot != NULL) {
        *dot    = '\0';
        setting = dot + 1;
        if (strcmp(setting, "persistence") == 0) {
            fprintf(stderr, "config: %s:%d: persistence is not per-engine, write \"persistence %s\"\n",
                    path, lineno, value);
            return -1;
        }
        eng = engine_by_name(name);
        if (eng < 0) {
            fprintf(stderr, "config: %s:%d: unknown engine '%s' (want array, hash, rbtree or skiplist)\n",
                    path, lineno, name);
            return -1;
        }
    }

    size_t idx = SETTING_COUNT;
    for (size_t i = 0; i < SETTING_COUNT; i++) {
        if (strcmp(setting, settings[i].name) == 0) {
            idx = i;
            break;
        }
    }
    if (idx == SETTING_COUNT) {
        fprintf(stderr, "config: %s:%d: unknown setting '%s'\n", path, lineno, setting);
        return -1;
    }
    const struct kvs_setting *s = &settings[idx];

    size_t size = parse_size(value);
    if (size < s->min || size > s->max) {
        fprintf(stderr, "config: %s:%d: bad %s '%s' (want %zu..%zu bytes, k/m/g suffix allowed)\n",
                path, lineno, s->name, value, s->min, s->max);
        return -1;
    }

    if (eng < 0) {
        *field_of(&defaults, s) = size;
    } else {
        *field_of(&g_cfg.pool[eng], s) = size;
        overridden[eng][idx]           = 1;
    }
    return 0;
}

int kvs_config_load(const char *path, int must_exist) {
    set_defaults();

    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        if (errno == ENOENT && !must_exist) {
            resolve(); // no config file: defaults
            return 0;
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
        if (apply_line(path, lineno, name, value) != 0) {
            ret = -1;
            break;
        }
    }
    fclose(fp);

    if (ret == 0) {
        resolve();
        ret = check(path);
    }
    return ret;
}
