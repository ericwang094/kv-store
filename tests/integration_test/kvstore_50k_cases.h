#ifndef __KVSTORE_50K_CASES_H__
#define __KVSTORE_50K_CASES_H__

/*
 * The 50,000 pairs shared by test_kvstore_write_50k (writes them) and test_kvstore_read_50k
 * (reads them back): both take the same one-character argument <c>, and entry i of an
 * engine is key <c><key_prefix><i>, value <c><val_prefix><i>, for i = 1 .. count.
 * One table, so the two sides cannot drift apart.
 */

#define SERVER_IP   "127.0.0.1"
#define SERVER_PORT 9000

struct engine_case {
    const char *name;
    const char *prefix;     // command prefix
    const char *key_prefix; // key i is <c><key_prefix><i>
    const char *val_prefix; // value i is <c><val_prefix><i>
    int         count;      // pairs of this engine
};

static const struct engine_case cases[] = {
    {"array",    "A",  "arrk_", "arrv_", 10000},
    {"hash",     "H",  "hk_",   "hv_",   20000},
    {"rbtree",   "RB", "rbk_",  "rbv_",  10000},
    {"skiplist", "S",  "sk_",   "sv_",   10000},
};
#define NUM_ENGINES ((int)(sizeof(cases) / sizeof(cases[0])))

#endif
