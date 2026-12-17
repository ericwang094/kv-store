#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config/config.h"

/*
 * Every setting is one row of settings[]: its name and the function that parses and stores
 * its value. Laid out in the same sections as kvstore.conf; each section has its value
 * parsers and its cross-setting check. To add a setting: a field in struct kvs_config,
 * an apply_xxx function and a row in settings[].
 */

struct kvs_config g_cfg; // filled by kvs_config_load

#define LINE_FMT "config: %s:%d: " // "<path>:<lineno>" of the line being applied

// index of value in names[0..count), -1 if it is none of them
static int name_index(const char *const *names, int count, const char *value) {
    for (int i = 0; i < count; i++) {
        if (strcmp(value, names[i]) == 0) {
            return i;
        }
    }
    return -1;
}

// ===== server =====

// values are taken as written (no format or range check): the config file is trusted.
// path / lineno are unused here, but every apply_xxx has the same signature (see settings[])

static int apply_host_ip(const char *path, int lineno, const char *value) {
    (void)path;
    (void)lineno;
    snprintf(g_cfg.server.host_ip, sizeof(g_cfg.server.host_ip), "%s", value);
    return 0;
}

static int apply_server_port(const char *path, int lineno, const char *value) {
    (void)path;
    (void)lineno;
    g_cfg.server.port = (unsigned short)atoi(value);
    return 0;
}

// ===== replication =====

static const char *role_names[KVS_ROLE_END] = {
    [KVS_ROLE_MASTER]  = "master",
    [KVS_ROLE_REPLICA] = "replica",
};

const char *kvs_role_name(int role) {
    return (role >= KVS_ROLE_START && role < KVS_ROLE_END) ? role_names[role] : NULL;
}

static int apply_role(const char *path, int lineno, const char *value) {
    int role = name_index(role_names, KVS_ROLE_END, value);
    if (role < 0) {
        fprintf(stderr, LINE_FMT "bad role '%s' (want master or replica)\n", path, lineno, value);
        return -1;
    }
    g_cfg.repl.role = role;
    return 0;
}

static int apply_master_ip(const char *path, int lineno, const char *value) {
    (void)path;
    (void)lineno;
    snprintf(g_cfg.repl.master_ip, sizeof(g_cfg.repl.master_ip), "%s", value);
    return 0;
}

static int apply_master_port(const char *path, int lineno, const char *value) {
    (void)path;
    (void)lineno;
    g_cfg.repl.master_port = (unsigned short)atoi(value);
    return 0;
}

// a replica needs its master; a master must not name one (most likely a forgotten "role replica")
static int check_repl(const char *path) {
    int has_ip   = g_cfg.repl.master_ip[0] != '\0';
    int has_port = g_cfg.repl.master_port != 0;

    if (g_cfg.repl.role == KVS_ROLE_REPLICA) {
        if (!has_ip || !has_port) {
            fprintf(stderr, "config: %s: role replica needs master-ip and master-port\n", path);
            return -1;
        }
    } else if (has_ip || has_port) {
        fprintf(stderr, "config: %s: master-ip / master-port are only for role replica\n", path);
        return -1;
    }
    return 0;
}

// ===== persistence =====

static const char *persist_names[KVS_PERSIST_END] = {
    [KVS_PERSIST_SNAPSHOT] = "snapshot",
    [KVS_PERSIST_AOF]      = "aof",
    [KVS_PERSIST_NONE]     = "none",
};

const char *kvs_persist_name(int mode) {
    return (mode >= KVS_PERSIST_START && mode < KVS_PERSIST_END) ? persist_names[mode] : NULL;
}

static int apply_persistence(const char *path, int lineno, const char *value) {
    int mode = name_index(persist_names, KVS_PERSIST_END, value);
    if (mode < 0) {
        fprintf(stderr, LINE_FMT "bad persistence '%s' (want snapshot, aof or none)\n", path, lineno, value);
        return -1;
    }
    g_cfg.persist.mode = mode;
    return 0;
}

static int apply_dir(const char *path, int lineno, const char *value) {
    if (strlen(value) >= sizeof(g_cfg.persist.dir)) {
        fprintf(stderr, LINE_FMT "dir is too long\n", path, lineno);
        return -1;
    }
    // whether it exists is checked at startup, when the server chdir()s into it
    snprintf(g_cfg.persist.dir, sizeof(g_cfg.persist.dir), "%s", value);
    return 0;
}

// a file name inside dir: no '/' (dir alone says where the files are), not "." or ".."
static int apply_file_name(const char *path, int lineno, const char *setting, const char *value, char *out,
                           size_t size) {
    if (strchr(value, '/') != NULL || strcmp(value, ".") == 0 || strcmp(value, "..") == 0) {
        fprintf(stderr, LINE_FMT "bad %s '%s' (a file name in dir, without '/')\n", path, lineno, setting, value);
        return -1;
    }
    if (strlen(value) >= size) {
        fprintf(stderr, LINE_FMT "%s is too long\n", path, lineno, setting);
        return -1;
    }
    snprintf(out, size, "%s", value);
    return 0;
}

static int apply_dbfilename(const char *path, int lineno, const char *value) {
    return apply_file_name(path, lineno, "dbfilename", value, g_cfg.persist.dbfilename,
                           sizeof(g_cfg.persist.dbfilename));
}

static int apply_appendfilename(const char *path, int lineno, const char *value) {
    return apply_file_name(path, lineno, "appendfilename", value, g_cfg.persist.appendfilename,
                           sizeof(g_cfg.persist.appendfilename));
}

// "yes" -> 1, "no" -> 0
static int apply_yes_no(const char *path, int lineno, const char *setting, const char *value, int *out) {
    if (strcmp(value, "yes") == 0) {
        *out = 1;
    } else if (strcmp(value, "no") == 0) {
        *out = 0;
    } else {
        fprintf(stderr, LINE_FMT "bad %s '%s' (want yes or no)\n", path, lineno, setting, value);
        return -1;
    }
    return 0;
}

static int apply_snapshot_checksum(const char *path, int lineno, const char *value) {
    return apply_yes_no(path, lineno, "snapshot-checksum", value, &g_cfg.persist.snapshot_checksum);
}

static int apply_aof_load_truncated(const char *path, int lineno, const char *value) {
    return apply_yes_no(path, lineno, "aof-load-truncated", value, &g_cfg.persist.aof_load_truncated);
}

static int check_persist(const char *path) {
    if (g_cfg.persist.mode != KVS_PERSIST_NONE &&
        (g_cfg.persist.dbfilename[0] == '\0' || g_cfg.persist.appendfilename[0] == '\0')) {
        fprintf(stderr, "config: %s: persistence %s needs dbfilename and appendfilename\n", path,
                kvs_persist_name(g_cfg.persist.mode));
        return -1;
    }
    if (g_cfg.persist.mode == KVS_PERSIST_AOF && g_cfg.persist.aof_load_truncated < 0) {
        fprintf(stderr, "config: %s: persistence aof needs aof-load-truncated\n", path);
        return -1;
    }
    return 0;
}

// ===== memory pool (every engine's pool has this size) =====

// "10240", "10k", "1m", "1g" -> bytes (no range check: the config file is trusted)
static size_t parse_size(const char *value) {
    char  *end  = NULL;
    size_t size = strtoull(value, &end, 10);
    switch (*end) {
        case 'k': case 'K': return size << 10;
        case 'm': case 'M': return size << 20;
        case 'g': case 'G': return size << 30;
        default:            return size;
    }
}

static int apply_mempool_size(const char *path, int lineno, const char *value) {
    (void)path;
    (void)lineno;
    g_cfg.pool.mempool_size = parse_size(value);
    return 0;
}

static int apply_mempool_block_size(const char *path, int lineno, const char *value) {
    (void)path;
    (void)lineno;
    g_cfg.pool.mempool_block_size = parse_size(value);
    return 0;
}

static int check_pool(const char *path) {
    if (g_cfg.pool.mempool_block_size > g_cfg.pool.mempool_size) {
        fprintf(stderr, "config: %s: mempool-block-size (%zu) is bigger than mempool-size (%zu)\n", path,
                g_cfg.pool.mempool_block_size, g_cfg.pool.mempool_size);
        return -1;
    }
    return 0;
}

// ===== limits (checked on every new write, see kvs_limit_config) =====

static int apply_max_key_size(const char *path, int lineno, const char *value) {
    (void)path;
    (void)lineno;
    g_cfg.limit.max_key_size = parse_size(value);
    return 0;
}

static int apply_max_value_size(const char *path, int lineno, const char *value) {
    (void)path;
    (void)lineno;
    g_cfg.limit.max_value_size = parse_size(value);
    return 0;
}

// ===== every setting =====

// there are no defaults: a required setting must be in the file. The optional ones start
// as zero (g_cfg is a global): role master, master-ip "" and master-port 0 (not set)
struct kvs_setting {
    const char *name;
    int (*apply)(const char *path, int lineno, const char *value); // 0 ok, -1 bad value (printed)
    int required;
};

static const struct kvs_setting settings[] = {
    {"host-ip",            apply_host_ip,            1},
    {"port",               apply_server_port,        1},
    {"role",               apply_role,               0}, // missing: master
    {"master-ip",          apply_master_ip,          0}, // role replica only (check_repl)
    {"master-port",        apply_master_port,        0}, // role replica only (check_repl)
    {"persistence",        apply_persistence,        1},
    {"dir",                apply_dir,                1},
    {"dbfilename",         apply_dbfilename,         0}, // required unless persistence is none (check_persist)
    {"appendfilename",     apply_appendfilename,     0}, // required unless persistence is none (check_persist)
    {"snapshot-checksum",  apply_snapshot_checksum,  1},
    {"aof-load-truncated", apply_aof_load_truncated, 0}, // required for persistence aof (check_persist)
    {"mempool-size",       apply_mempool_size,       1},
    {"mempool-block-size", apply_mempool_block_size, 1},
    {"max-key-size",       apply_max_key_size,       1},
    {"max-value-size",     apply_max_value_size,     1},
};

#define SETTING_COUNT (sizeof(settings) / sizeof(settings[0]))

// ===== reading the file =====

static int seen[SETTING_COUNT]; // settings[i] was in the file

// apply one "name value" line. 0 ok, -1 on error (message printed)
static int apply_line(const char *path, int lineno, const char *name, const char *value) {
    for (size_t i = 0; i < SETTING_COUNT; i++) {
        if (strcmp(name, settings[i].name) == 0) {
            seen[i] = 1;
            return settings[i].apply(path, lineno, value);
        }
    }
    fprintf(stderr, LINE_FMT "unknown setting '%s'\n", path, lineno, name);
    return -1;
}

// every required setting was in the file
static int check_required(const char *path) {
    int ret = 0;
    for (size_t i = 0; i < SETTING_COUNT; i++) {
        if (settings[i].required && !seen[i]) {
            fprintf(stderr, "config: %s: missing '%s'\n", path, settings[i].name);
            ret = -1; // keep going: list every missing one at once
        }
    }
    return ret;
}

// once the whole file is read: required settings, then the rules that involve more than one
static int check(const char *path) {
    if (check_required(path) != 0 || check_repl(path) != 0 || check_persist(path) != 0 || check_pool(path) != 0) {
        return -1;
    }
    return 0;
}

int kvs_config_load(const char *path) {
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        fprintf(stderr, "config: cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }

    g_cfg.persist.aof_load_truncated = -1; // not set, unlike the other optional settings' 0

    char line[2048];
    int  lineno = 0;
    int  ret    = 0;
    while (ret == 0 && fgets(line, sizeof(line), fp) != NULL) {
        lineno++;

        char *comment = strchr(line, '#'); // a comment line, or a comment after the value
        if (comment != NULL) {
            *comment = '\0';
        }

        char name[64], value[1024], extra[2]; // value: room for a dir path
        int  n = sscanf(line, " %63s %1023s %1s", name, value, extra);
        if (n <= 0) {
            continue; // blank line or comment
        }
        if (n != 2) {
            fprintf(stderr, LINE_FMT "expected \"name value\"\n", path, lineno);
            ret = -1;
        } else {
            ret = apply_line(path, lineno, name, value);
        }
    }
    fclose(fp);

    return ret == 0 ? check(path) : ret;
}
