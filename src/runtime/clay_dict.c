/*
 * dict.c - Dict (HashMap) object implementation. Entries iterate in the
 * order their keys were first added (each, keys, values, toString, ...).
 */
#include "clay.h"
#include <string.h>

/* String comparison for dict keys (non-static, used by object.c clone) */
int dict_str_compare(ht_key_t a, ht_key_t b) {
    return strcmp((const char *)a, (const char *)b) == 0;
}

static HashTable *dict_ht_create(void) {
    HashTable *ht = ht_create();
    ht_set_hash_func(ht, HT_HASH_STRING);
    ht_set_compare_func(ht, dict_str_compare);
    return ht;
}

/* --- Insertion order ---
 * The hash table maps key -> value; `order` lists the same key strings (the
 * table owns them) in the order they were first added. A removed key leaves
 * a NULL hole, compacted when holes outnumber live keys. */
typedef struct ClayDictOrder {
    const char **keys;
    size_t len, cap, dead;
} ClayDictOrder;

static ClayDictOrder *order_of(ClayObject *d) {
    if (!d->as.dict.order)
        d->as.dict.order = (ClayDictOrder *)calloc(1, sizeof(ClayDictOrder));
    return d->as.dict.order;
}

static void order_compact(ClayDictOrder *o) {
    size_t j = 0;
    for (size_t i = 0; i < o->len; i++)
        if (o->keys[i]) o->keys[j++] = o->keys[i];
    o->len = j;
    o->dead = 0;
}

static void order_push(ClayObject *d, const char *key) {
    ClayDictOrder *o = order_of(d);
    if (o->dead > 0 && o->dead * 2 >= o->len) order_compact(o);
    if (o->len == o->cap) {
        o->cap = o->cap ? o->cap * 2 : 8;
        o->keys = (const char **)realloc(o->keys, o->cap * sizeof(char *));
    }
    o->keys[o->len++] = key;
}

/* Forget `key` in the order; returns the stored key string (to free) */
static const char *order_remove(ClayObject *d, const char *key) {
    ClayDictOrder *o = d->as.dict.order;
    if (!o) return NULL;
    for (size_t i = 0; i < o->len; i++) {
        if (o->keys[i] && strcmp(o->keys[i], key) == 0) {
            const char *stored = o->keys[i];
            o->keys[i] = NULL;
            o->dead++;
            return stored;
        }
    }
    return NULL;
}

/* (no lock: the collector, dealloc, and callers that hold the dict's lock
 * or have the only reference; see dict_item) */
int clay_dict_next(ClayObject *d, size_t *pos, const char **key, ClayValue *val) {
    ClayDictOrder *o = d->as.dict.order;
    if (!o) return 0;
    while (*pos < o->len) {
        const char *k = o->keys[(*pos)++];
        if (!k) continue;
        *key = k;
        *val = (ClayValue)(uintptr_t)ht_find(d->as.dict.map, (ht_key_t)k);
        return 1;
    }
    return 0;
}

static void release_value(ClayValue cv) {
    if (CLAY_IS_PTR(cv) && !CLAY_IS_NIL(cv) && cv != CLAY_TRUE && cv != CLAY_FALSE)
        clay_release(CLAY_OBJ(cv));
}

static void retain_value(ClayValue cv) {
    if (CLAY_IS_PTR(cv) && !CLAY_IS_NIL(cv) && cv != CLAY_TRUE && cv != CLAY_FALSE)
        clay_retain(CLAY_OBJ(cv));
}

/* --- Threads ---
 * A dict's table and order are read and changed under its lock
 * (clay_obj_lock), never held across Clay code or a release. A method that
 * runs Clay code walks the entries with dict_item: in the thread-safe build it
 * holds the entry (the key as a new String, as a remove frees the table's copy,
 * and the value retained, both on the unwind list) until DICT_ITEM_DONE;
 * without threads it is the plain read (clay_dict_next) it always was. */
typedef struct {
    const char *key;
    ClayValue   val;
    ClayObject *key_str;   /* thread-safe build: the held key */
} DictItem;

static int item_held(ClayValue v) {
    return CLAY_IS_PTR(v) && !CLAY_IS_NIL(v) && v != CLAY_TRUE && v != CLAY_FALSE;
}

#ifdef CLAY_THREAD_SAFE
static int dict_item(ClayObject *d, size_t *pos, DictItem *it) {
    const char *k;
    ClayValue v;
    clay_obj_lock(d);
    int ok = clay_dict_next(d, pos, &k, &v);
    if (ok) {
        it->key_str = clay_string_new(k);
        clay_retain_val(v);
    }
    clay_obj_unlock(d);
    if (!ok) return 0;
    clay_unwind_push(it->key_str);
    if (item_held(v)) clay_unwind_push(CLAY_OBJ(v));
    it->key = it->key_str->as.string.data;
    it->val = v;
    return 1;
}
static void dict_item_done(DictItem *it) {
    if (item_held(it->val)) { clay_unwind_pop(); clay_release(CLAY_OBJ(it->val)); }
    clay_unwind_pop();
    clay_release(it->key_str);
}
#define DICT_ITEM_DONE(it) dict_item_done(&(it))
#else
static int dict_item(ClayObject *d, size_t *pos, DictItem *it) {
    it->key_str = NULL;
    return clay_dict_next(d, pos, &it->key, &it->val);
}
#define DICT_ITEM_DONE(it) ((void)0)
#endif

ClayObject *clay_dict_new(void) {
    ClayObject *obj = clay_object_new();
    obj->type = CLAY_TYPE_DICT;
    obj->parent = clay_Dict;
    if (clay_Dict) clay_retain(clay_Dict);
    obj->as.dict.map = dict_ht_create();
    obj->as.dict.order = NULL;
    return obj;
}

/* A clone of a Dict starts with a copy of its entries, in the same order */
void clay_dict_copy_into(ClayObject *dst, ClayObject *src) {
    dst->as.dict.map = dict_ht_create();
    dst->as.dict.order = NULL;
    clay_obj_lock(src);   /* (dst is new: setting into it under src's lock is fine) */
    if (src->as.dict.map) {
        size_t pos = 0;
        const char *key;
        ClayValue val;
        while (clay_dict_next(src, &pos, &key, &val)) clay_dict_set(dst, key, val);
    }
    clay_obj_unlock(src);
}

/* Release every value and key, and the table and order themselves */
void clay_dict_free_contents(ClayObject *d) {
    size_t pos = 0;
    const char *key;
    ClayValue val;
    while (clay_dict_next(d, &pos, &key, &val)) {
        release_value(val);
        free((void *)key);
    }
    if (d->as.dict.map) ht_free(d->as.dict.map);
    if (d->as.dict.order) {
        free(d->as.dict.order->keys);
        free(d->as.dict.order);
    }
    d->as.dict.map = NULL;
    d->as.dict.order = NULL;
}

void clay_dict_set(ClayObject *dict, const char *key, ClayValue val) {
    retain_value(val);   /* first, in case val is the one being replaced */
    ClayValue old = CLAY_NIL;
    clay_obj_lock(dict);
    if (ht_contains(dict->as.dict.map, (ht_key_t)key)) {
        old = (ClayValue)(uintptr_t)ht_find(dict->as.dict.map, (ht_key_t)key);
        /* ht_add replaces the value and keeps the existing key (and its place) */
        ht_add(dict->as.dict.map, (ht_key_t)key, (ht_value_t)(uintptr_t)val);
    } else {
        char *key_copy = strdup(key);
        ht_add(dict->as.dict.map, (ht_key_t)key_copy, (ht_value_t)(uintptr_t)val);
        order_push(dict, key_copy);
    }
    clay_obj_unlock(dict);
    release_value(old);
}

/* (borrowed: a dict other threads change can free it; see clay_dict_get_owned) */
ClayValue clay_dict_get(ClayObject *dict, const char *key) {
    clay_obj_lock(dict);
    ht_value_t val = ht_find(dict->as.dict.map, (ht_key_t)key);
    clay_obj_unlock(dict);
    if (!val) return CLAY_NIL;
    return (ClayValue)(uintptr_t)val;
}

/* The value for key, retained; *found says whether the key is there */
static ClayValue clay_dict_get_owned(ClayObject *dict, const char *key, int *found) {
    clay_obj_lock(dict);
    *found = ht_contains(dict->as.dict.map, (ht_key_t)key);
    ClayValue v = *found ? (ClayValue)(uintptr_t)ht_find(dict->as.dict.map, (ht_key_t)key) : CLAY_NIL;
    retain_value(v);
    clay_obj_unlock(dict);
    return v;
}

int clay_dict_has(ClayObject *dict, const char *key) {
    clay_obj_lock(dict);
    int has = ht_contains(dict->as.dict.map, (ht_key_t)key);
    clay_obj_unlock(dict);
    return has;
}

void clay_dict_remove(ClayObject *dict, const char *key) {
    clay_obj_lock(dict);
    if (!ht_contains(dict->as.dict.map, (ht_key_t)key)) { clay_obj_unlock(dict); return; }
    ClayValue old = (ClayValue)(uintptr_t)ht_find(dict->as.dict.map, (ht_key_t)key);
    const char *stored = order_remove(dict, key);
    ht_remove(dict->as.dict.map, (ht_key_t)key);
    clay_obj_unlock(dict);
    free((void *)stored);          /* the table's copy of the key */
    release_value(old);
}

size_t clay_dict_size(ClayObject *dict) {
    clay_obj_lock(dict);
    size_t n = ht_size(dict->as.dict.map);
    clay_obj_unlock(dict);
    return n;
}

/* --- Dict methods --- */

/* A Dict key: a string's text, NULL for nil; anything else raises (keys are
 * strings -- a number key used to be dropped without a word) */
static const char *dict_key(const char *who, ClayValue key) {
    if (CLAY_IS_NIL(key)) return NULL;
    if (!CLAY_IS_TYPE(key, CLAY_TYPE_STRING))
        clay_raise_argument_error(who, "Dict keys are strings (use key toString)");
    /* Keys are stored as C strings, so one with a NUL byte can't be told
     * apart from its prefix: set refuses it, and the others find nothing */
    ClayObject *k = CLAY_OBJ(key);
    if (memchr(k->as.string.data, 0, k->as.string.length)) {
        if (strcmp(who, "set") == 0)
            clay_raise_argument_error(who, "a Dict key can't contain a NUL byte");
        return NULL;
    }
    return k->as.string.data;
}

static ClayValue dict_set(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 2) return CLAY_VAL(self);
    const char *key = dict_key("set", argv[0]);
    if (!key) clay_raise_argument_error("set", "a Dict key can't be nil");
    clay_dict_set(self, key, argv[1]);
    return CLAY_VAL(self);
}

/* get(key) / get(key, default): the default (nil without one) when the key
 * isn't there; a key that holds nil gives nil */
static ClayValue dict_get(ClayObject *self, int argc, ClayValue *argv) {
    const char *key = argc < 1 ? NULL : dict_key("get", argv[0]);
    ClayValue dflt = argc > 1 ? argv[1] : CLAY_NIL;
    int found = 0;
    ClayValue result = key ? clay_dict_get_owned(self, key, &found) : CLAY_NIL;
    if (!found) return dflt;   /* an argument: borrowed */
    return result;
}

static ClayValue dict_has(ClayObject *self, int argc, ClayValue *argv) {
    const char *key = argc < 1 ? NULL : dict_key("has", argv[0]);
    if (!key) return CLAY_FALSE;
    return clay_dict_has(self, key) ? CLAY_TRUE : CLAY_FALSE;
}

static ClayValue dict_remove(ClayObject *self, int argc, ClayValue *argv) {
    const char *key = argc < 1 ? NULL : dict_key("remove", argv[0]);
    if (!key) return CLAY_VAL(self);
    clay_dict_remove(self, key);
    return CLAY_VAL(self);
}

static ClayValue dict_size(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return clay_int((intptr_t)clay_dict_size(self));
}

static ClayValue dict_keys(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *arr = clay_array_new();
    size_t pos = 0;
    const char *key;
    ClayValue val;
    clay_obj_lock(self);   /* (arr and the strings are new: no other thread has them) */
    while (clay_dict_next(self, &pos, &key, &val)) {
        ClayObject *ks = clay_string_new(key);
        clay_array_append(arr, CLAY_VAL(ks));
        clay_release(ks);
    }
    clay_obj_unlock(self);
    return CLAY_VAL(arr);
}

static ClayValue dict_values(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *arr = clay_array_new();
    size_t pos = 0;
    const char *key;
    ClayValue val;
    clay_obj_lock(self);
    while (clay_dict_next(self, &pos, &key, &val)) clay_array_append(arr, val);
    clay_obj_unlock(self);
    return CLAY_VAL(arr);
}

static ClayValue dict_each(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;
    size_t pos = 0;
    DictItem it;
    while (dict_item(self, &pos, &it)) {
        ClayObject *key_str = clay_string_new(it.key);
        ClayValue args[2] = { CLAY_VAL(key_str), it.val };
        clay_unwind_push(key_str);   /* released if the block raises or returns */
        ClayValue ret = clay_send(CLAY_OBJ(argv[0]), "value", 2, args);
        clay_unwind_pop();
        clay_release_val(ret);
        clay_release(key_str);
        DICT_ITEM_DONE(it);
    }
    return CLAY_VAL(self);
}

static ClayValue dict_toString(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    char *buf = (char *)malloc(256);
    size_t cap = 256, len = 0;
    buf[len++] = '{';

    size_t pos = 0;
    DictItem it;
    int first = 1;
    while (dict_item(self, &pos, &it)) {
        if (!first) { buf[len++] = ','; buf[len++] = ' '; }
        first = 0;

        const char *ks = it.key;
        ClayValue val = it.val;
        size_t klen = strlen(ks);

        /* Value to string */
        ClayValue cv = val;
        const char *vs;
        char numbuf[32];
        ClayValue sv = CLAY_NIL;
        if (CLAY_IS_INT(cv)) {
            snprintf(numbuf, sizeof(numbuf), "%lld", (long long)clay_to_int(cv));
            vs = numbuf;
        } else if (CLAY_IS_NIL(cv)) {
            vs = "nil";
        } else {
            sv = clay_send_owned(cv, "toString", 0, NULL);
            vs = clay_string_data(CLAY_OBJ(sv));
        }
        size_t vlen = strlen(vs);

        /* Grow buffer: key + ": " + value + ", " + safety */
        while (len + klen + vlen + 8 > cap) {
            cap *= 2;
            buf = (char *)realloc(buf, cap);
        }

        memcpy(buf + len, ks, klen);
        len += klen;
        buf[len++] = ':';
        buf[len++] = ' ';
        memcpy(buf + len, vs, vlen);
        len += vlen;
        if (!CLAY_IS_NIL(sv)) clay_release(CLAY_OBJ(sv));
        DICT_ITEM_DONE(it);
    }

    if (len + 2 > cap) { cap *= 2; buf = (char *)realloc(buf, cap); }
    buf[len++] = '}';
    buf[len] = '\0';

    ClayObject *result = clay_string_new(buf);
    free(buf);
    return CLAY_VAL(result);
}

static ClayValue dict_equals(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_OBJ(argv[0])) return CLAY_FALSE;
    ClayObject *other = CLAY_OBJ(argv[0]);
    if (other->type != CLAY_TYPE_DICT) return CLAY_FALSE;
    if (self == other) return CLAY_TRUE;
    if (clay_dict_size(self) != clay_dict_size(other)) return CLAY_FALSE;
    size_t pos = 0;
    DictItem it;
    while (dict_item(self, &pos, &it)) {
        int found;
        ClayValue b = clay_dict_get_owned(other, it.key, &found);
        int same = 0;
        if (found) {
            if (item_held(b)) clay_unwind_push(CLAY_OBJ(b));   /* (released if == raises) */
            ClayValue eq = clay_send_val(it.val, "==", 1, &b);
            same = eq == CLAY_TRUE;
            clay_release_val(eq);
            if (item_held(b)) clay_unwind_pop();
        }
        release_value(b);
        DICT_ITEM_DONE(it);
        if (!same) return CLAY_FALSE;
    }
    return CLAY_TRUE;
}

static ClayValue dict_neq(ClayObject *self, int argc, ClayValue *argv) {
    return dict_equals(self, argc, argv) == CLAY_TRUE ? CLAY_FALSE : CLAY_TRUE;
}

static ClayValue dict_merge(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_OBJ(argv[0])) return CLAY_VAL(self);
    ClayObject *other = CLAY_OBJ(argv[0]);
    if (other->type != CLAY_TYPE_DICT) return CLAY_VAL(self);
    size_t pos = 0;
    DictItem it;
    while (dict_item(other, &pos, &it)) {   /* (one dict's lock at a time) */
        clay_dict_set(self, it.key, it.val);
        DICT_ITEM_DONE(it);
    }
    return CLAY_VAL(self);
}

static ClayValue dict_entries(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *arr = clay_array_new();
    size_t pos = 0;
    const char *key;
    ClayValue val;
    clay_obj_lock(self);
    while (clay_dict_next(self, &pos, &key, &val)) {
        ClayObject *pair = clay_array_new();
        ClayObject *ks = clay_string_new(key);
        clay_array_append(pair, CLAY_VAL(ks));
        clay_release(ks);
        clay_array_append(pair, val);
        clay_array_append(arr, CLAY_VAL(pair));
        clay_release(pair);
    }
    clay_obj_unlock(self);
    return CLAY_VAL(arr);
}

static ClayValue dict_clear(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    /* the old entries are freed after the dict has its new table: freeing
     * them releases values (not under the lock) */
    ClayObject old;
    HashTable *fresh = dict_ht_create();
    clay_obj_lock(self);
    old.as.dict = self->as.dict;
    self->as.dict.map = fresh;
    self->as.dict.order = NULL;
    clay_obj_unlock(self);
    clay_dict_free_contents(&old);
    return CLAY_VAL(self);
}

void clay_dict_init_methods(ClayObject *proto) {
    clay_set_method_n(proto, "set", dict_set, 2);
    clay_set_method_n(proto, "get", dict_get, 2);
    clay_set_method_n(proto, "has", dict_has, 1);
    clay_set_method_n(proto, "remove", dict_remove, 1);
    clay_set_method_n(proto, "size", dict_size, 0);
    clay_set_method_n(proto, "keys", dict_keys, 0);
    clay_set_method_n(proto, "values", dict_values, 0);
    clay_set_method_n(proto, "each", dict_each, 1);
    clay_set_method_n(proto, "toString", dict_toString, 0);
    clay_set_method_n(proto, "==", dict_equals, 1);
    clay_set_method_n(proto, "!=", dict_neq, 1);
    clay_set_method_n(proto, "merge", dict_merge, 1);
    clay_set_method_n(proto, "entries", dict_entries, 0);
    clay_set_method_n(proto, "clear", dict_clear, 0);
}
