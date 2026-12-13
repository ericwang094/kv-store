#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kv_engine/kvs_rbtree.h"

/*
 * Red-black tree (CLRS style, with a shared nil sentinel).
 *
 * Every leaf and root->parent point at inst->nil, so the fix-up code never
 * has to check for NULL. nil is always BLACK.
 *
 * Keys are compared with kvs_key_cmp (bytes, then length), so traversal visits keys in
 * sorted order.
 */

static void _free_node(mempool_t *m, rbtree_node *node) {
    kvs_free(m, node->key);
    kvs_free(m, node->value);
    kvs_free(m, node);
}

static rbtree_node *_create_node(kvs_rbtree_t *T, const char *key, size_t klen, const char *value,
                                 size_t vlen) {
    rbtree_node *node = (rbtree_node *)kvs_malloc(T->pool, sizeof(rbtree_node));
    if (!node)
        return NULL;

    node->key = kvs_memdup(T->pool, key, klen);
    if (node->key == NULL) {
        kvs_free(T->pool, node);
        return NULL;
    }

    node->value = kvs_memdup(T->pool, value, vlen);
    if (node->value == NULL) {
        kvs_free(T->pool, node->key);
        kvs_free(T->pool, node);
        return NULL;
    }

    node->klen = klen;
    node->vlen = vlen;

    node->color  = RED;
    node->left   = T->nil;
    node->right  = T->nil;
    node->parent = T->nil;
    return node;
}

static rbtree_node *_search(kvs_rbtree_t *T, const char *key, size_t klen) {
    rbtree_node *node = T->root;
    while (node != T->nil) {
        int cmp = kvs_key_cmp(key, klen, node->key, node->klen);
        if (cmp < 0)
            node = node->left;
        else if (cmp > 0)
            node = node->right;
        else
            return node;
    }
    return T->nil;
}

static rbtree_node *_mini(kvs_rbtree_t *T, rbtree_node *x) {
    while (x->left != T->nil)
        x = x->left;
    return x;
}

/*
 *      x               y
 *     / \             / \
 *    a   y    ==>    x   c
 *       / \         / \
 *      b   c       a   b
 */
static void _left_rotate(kvs_rbtree_t *T, rbtree_node *x) {
    rbtree_node *y = x->right;

    x->right = y->left;
    if (y->left != T->nil)
        y->left->parent = x;

    y->parent = x->parent;
    if (x->parent == T->nil)
        T->root = y;
    else if (x == x->parent->left)
        x->parent->left = y;
    else
        x->parent->right = y;

    y->left   = x;
    x->parent = y;
}

static void _right_rotate(kvs_rbtree_t *T, rbtree_node *y) {
    rbtree_node *x = y->left;

    y->left = x->right;
    if (x->right != T->nil)
        x->right->parent = y;

    x->parent = y->parent;
    if (y->parent == T->nil)
        T->root = x;
    else if (y == y->parent->right)
        y->parent->right = x;
    else
        y->parent->left = x;

    x->right  = y;
    y->parent = x;
}

static void _insert_fixup(kvs_rbtree_t *T, rbtree_node *z) {
    while (z->parent->color == RED) {
        if (z->parent == z->parent->parent->left) {
            rbtree_node *y = z->parent->parent->right; // uncle
            if (y->color == RED) {
                z->parent->color         = BLACK;
                y->color                 = BLACK;
                z->parent->parent->color = RED;
                z                        = z->parent->parent;
            } else {
                if (z == z->parent->right) {
                    z = z->parent;
                    _left_rotate(T, z);
                }
                z->parent->color         = BLACK;
                z->parent->parent->color = RED;
                _right_rotate(T, z->parent->parent);
            }
        } else {
            rbtree_node *y = z->parent->parent->left; // uncle
            if (y->color == RED) {
                z->parent->color         = BLACK;
                y->color                 = BLACK;
                z->parent->parent->color = RED;
                z                        = z->parent->parent;
            } else {
                if (z == z->parent->left) {
                    z = z->parent;
                    _right_rotate(T, z);
                }
                z->parent->color         = BLACK;
                z->parent->parent->color = RED;
                _left_rotate(T, z->parent->parent);
            }
        }
    }
    T->root->color = BLACK;
}

// put v where u was (u's subtree is replaced by v's)
static void _transplant(kvs_rbtree_t *T, rbtree_node *u, rbtree_node *v) {
    if (u->parent == T->nil)
        T->root = v;
    else if (u == u->parent->left)
        u->parent->left = v;
    else
        u->parent->right = v;
    v->parent = u->parent; // may write nil->parent, which is fine
}

static void _delete_fixup(kvs_rbtree_t *T, rbtree_node *x) {
    while (x != T->root && x->color == BLACK) {
        if (x == x->parent->left) {
            rbtree_node *w = x->parent->right; // sibling
            if (w->color == RED) {
                w->color         = BLACK;
                x->parent->color = RED;
                _left_rotate(T, x->parent);
                w = x->parent->right;
            }
            if (w->left->color == BLACK && w->right->color == BLACK) {
                w->color = RED;
                x        = x->parent;
            } else {
                if (w->right->color == BLACK) {
                    w->left->color = BLACK;
                    w->color       = RED;
                    _right_rotate(T, w);
                    w = x->parent->right;
                }
                w->color         = x->parent->color;
                x->parent->color = BLACK;
                w->right->color  = BLACK;
                _left_rotate(T, x->parent);
                x = T->root;
            }
        } else {
            rbtree_node *w = x->parent->left; // sibling
            if (w->color == RED) {
                w->color         = BLACK;
                x->parent->color = RED;
                _right_rotate(T, x->parent);
                w = x->parent->left;
            }
            if (w->right->color == BLACK && w->left->color == BLACK) {
                w->color = RED;
                x        = x->parent;
            } else {
                if (w->left->color == BLACK) {
                    w->right->color = BLACK;
                    w->color        = RED;
                    _left_rotate(T, w);
                    w = x->parent->left;
                }
                w->color         = x->parent->color;
                x->parent->color = BLACK;
                w->left->color   = BLACK;
                _right_rotate(T, x->parent);
                x = T->root;
            }
        }
    }
    x->color = BLACK;
}

static void _delete_node(kvs_rbtree_t *T, rbtree_node *z) {
    rbtree_node  *y                = z;
    unsigned char y_original_color = y->color;
    rbtree_node  *x;

    if (z->left == T->nil) {
        x = z->right;
        _transplant(T, z, z->right);
    } else if (z->right == T->nil) {
        x = z->left;
        _transplant(T, z, z->left);
    } else {
        y                = _mini(T, z->right); // successor
        y_original_color = y->color;
        x                = y->right;
        if (y->parent == z) {
            x->parent = y; // x may be nil
        } else {
            _transplant(T, y, y->right);
            y->right         = z->right;
            y->right->parent = y;
        }
        _transplant(T, z, y);
        y->left         = z->left;
        y->left->parent = y;
        y->color        = z->color;
    }

    if (y_original_color == BLACK)
        _delete_fixup(T, x);
}

static void _destroy_subtree(kvs_rbtree_t *T, rbtree_node *node) {
    // post-order; depth is bounded by 2*log2(n+1), so recursion is safe
    if (node == T->nil)
        return;
    _destroy_subtree(T, node->left);
    _destroy_subtree(T, node->right);
    _free_node(T->pool, node);
}

static int _traversal(kvs_rbtree_t *T, rbtree_node *node, kvs_traversal_cb cb, void *ctx) {
    if (node == T->nil)
        return 0;

    int ret = _traversal(T, node->left, cb, ctx);
    if (ret != 0)
        return ret;

    ret = cb(node->key, node->klen, node->value, node->vlen, ctx);
    if (ret != 0)
        return ret;

    return _traversal(T, node->right, cb, ctx);
}

/* ---------------- public interface ---------------- */

int kvs_rbtree_create(mempool_t *m, kvs_rbtree_t *inst) {
    if (!m || !inst)
        return -1;
    if (inst->nil) // already created
        return -1;

    // sentinel is not a key/value node, keep it out of the pool (like hash->nodes)
    inst->nil = (rbtree_node *)calloc(1, sizeof(rbtree_node));
    if (!inst->nil)
        return -1;

    inst->nil->color  = BLACK;
    inst->nil->left   = inst->nil;
    inst->nil->right  = inst->nil;
    inst->nil->parent = inst->nil;

    inst->root  = inst->nil;
    inst->pool  = m;
    inst->count = 0;

    return 0;
}

void kvs_rbtree_destory(kvs_rbtree_t *inst) {
    if (!inst || !inst->nil)
        return;

    _destroy_subtree(inst, inst->root);

    free(inst->nil);
    inst->nil   = NULL;
    inst->root  = NULL;
    inst->pool  = NULL;
    inst->count = 0;
}

// return < 0 error, == 0 success, > 0 already exists
int kvs_rbtree_set(kvs_rbtree_t *inst, const char *key, size_t klen, const char *value, size_t vlen) {
    if (!inst || !inst->nil || !key || !value)
        return -1;

    rbtree_node *y = inst->nil;
    rbtree_node *x = inst->root;
    int          cmp = 0;

    while (x != inst->nil) {
        y   = x;
        cmp = kvs_key_cmp(key, klen, x->key, x->klen);
        if (cmp < 0)
            x = x->left;
        else if (cmp > 0)
            x = x->right;
        else
            return 1; // exist
    }

    rbtree_node *z = _create_node(inst, key, klen, value, vlen);
    if (z == NULL)
        return -2;

    z->parent = y;
    if (y == inst->nil)
        inst->root = z;
    else if (cmp < 0)
        y->left = z;
    else
        y->right = z;

    _insert_fixup(inst, z);
    inst->count++;

    return 0;
}

// the stored value (its length in *vlen, if vlen is not NULL), NULL if not stored
const char *kvs_rbtree_get(kvs_rbtree_t *inst, const char *key, size_t klen, size_t *vlen) {
    if (!inst || !inst->nil || !key)
        return NULL;

    rbtree_node *node = _search(inst, key, klen);
    if (node == inst->nil)
        return NULL;

    if (vlen)
        *vlen = node->vlen;
    return node->value;
}

// return < 0 error, == 0 success, > 0 not exist
int kvs_rbtree_del(kvs_rbtree_t *inst, const char *key, size_t klen) {
    if (!inst || !inst->nil || !key)
        return -1;

    rbtree_node *node = _search(inst, key, klen);
    if (node == inst->nil)
        return 1;

    _delete_node(inst, node);
    _free_node(inst->pool, node);
    inst->count--;

    return 0;
}

// return < 0 error, == 0 success, > 0 not exist
int kvs_rbtree_mod(kvs_rbtree_t *inst, const char *key, size_t klen, const char *value, size_t vlen) {
    if (!inst || !inst->nil || !key || !value)
        return -1;

    rbtree_node *node = _search(inst, key, klen);
    if (node == inst->nil)
        return 1;

    // allocate the new value first: on failure the old value is still valid
    char *kvalue = kvs_memdup(inst->pool, value, vlen);
    if (kvalue == NULL)
        return -2;

    kvs_free(inst->pool, node->value);
    node->value = kvalue;
    node->vlen  = vlen;

    return 0;
}

// return 0 exist, 1 not exist
int kvs_rbtree_exist(kvs_rbtree_t *inst, const char *key, size_t klen) {
    return kvs_rbtree_get(inst, key, klen, NULL) != NULL ? 0 : 1;
}

int kvs_rbtree_count(kvs_rbtree_t *inst) { return inst ? inst->count : 0; }

int kvs_rbtree_traversal(kvs_rbtree_t *inst, kvs_traversal_cb cb, void *ctx) {
    if (!inst || !inst->nil || !cb)
        return -1;

    return _traversal(inst, inst->root, cb, ctx);
}
