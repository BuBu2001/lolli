#include "lolli.h"
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/select.h>
#include <errno.h>
#include <time.h>
#include <math.h>
#include <signal.h>

VM vm = {0};

#define GC_ROOT_MAX 16384
Value gc_roots[GC_ROOT_MAX];
int gc_root_count = 0;

void push_root(Value v) { 
    if (gc_root_count < GC_ROOT_MAX) gc_roots[gc_root_count++] = v; 
    else { fprintf(stderr, "lolli: GC roots overflow!\n"); exit(1); }
}
void pop_root() { if (gc_root_count > 0) gc_root_count--; }

/* ---------- Forward declarations ---------- */
static Value bi_push(Env *e, Value *a, int n);
static Value call_value(Value f, Value *args, int nargs);
static Value eval(Env *env, Node *n);
typedef enum { SIG_NORMAL, SIG_RETURN, SIG_BREAK, SIG_CONTINUE } Signal;
static Signal exec_stmt(Env *env, Node *n, Value *retval);
static Signal exec_block(Env *env, Node *block, Value *retval);

typedef struct { const char *p; } JParser;
static Value jparse_value(JParser *j);
static void json_stringify_val(Value v, FILE *f);

/* ---------- GC Allocator & Collector ---------- */
static void *gc_alloc(size_t size, ObjType type) {
    Obj *obj = calloc(1, size);
    if (!obj) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
    obj->type = type;
    obj->marked = false;
    obj->next = vm.objects;
    vm.objects = obj;
    vm.num_objects++;
    return obj;
}

static void mark_value(Value v);
static void mark_object(Obj *obj);

static void mark_object(Obj *obj) {
    if (!obj || obj->marked) return;
    obj->marked = true;
    switch (obj->type) {
        case OBJ_STRING: break;
        case OBJ_RANGE: break;
        case OBJ_MODULE: break;
        case OBJ_BYTES: break;
        case OBJ_LIST: {
            ObjList *l = (ObjList*)obj;
            for (int i = 0; i < l->len; i++) mark_value(l->items[i]);
            break;
        }
        case OBJ_MAP: {
            ObjMap *m = (ObjMap*)obj;
            for (int i = 0; i < m->len; i++) {
                mark_value(m->entries[i].key);
                mark_value(m->entries[i].val);
            }
            break;
        }
        case OBJ_FN: {
            ObjFn *f = (ObjFn*)obj;
            mark_object((Obj*)f->closure);
            break;
        }
        case OBJ_FILE: break;
        case OBJ_ENV: {
            Env *e = (Env*)obj;
            mark_object((Obj*)e->parent);
            for (int i = 0; i < e->len; i++) mark_value(e->vals[i]);
            break;
        }
    }
}

static void mark_value(Value v) {
    switch (v.kind) {
        case V_STR: mark_object((Obj*)v.str); break;
        case V_LIST: mark_object((Obj*)v.list); break;
        case V_MAP: mark_object((Obj*)v.map); break;
        case V_FN: mark_object((Obj*)v.fn); break;
        case V_FILE: mark_object((Obj*)v.file); break;
        case V_RANGE: mark_object((Obj*)v.range); break;
        case V_MODULE: mark_object((Obj*)v.module); break;
        case V_BYTES: mark_object((Obj*)v.bytes); break;
        default: break;
    }
}

void gc_collect(void) {
    if (!vm.global_env) return;
    mark_object((Obj*)vm.global_env);
    mark_object((Obj*)vm.current_env);
    for (int i = 0; i < gc_root_count; i++) mark_value(gc_roots[i]);

    Obj **obj = &vm.objects;
    while (*obj) {
        if (!(*obj)->marked) {
            Obj *unreached = *obj;
            *obj = unreached->next;
            switch(unreached->type) {
                case OBJ_STRING: free(((ObjString*)unreached)->chars); break;
                case OBJ_LIST: free(((ObjList*)unreached)->items); break;
                case OBJ_MAP: free(((ObjMap*)unreached)->entries); break;
                case OBJ_FN: break;
                case OBJ_MODULE: break;
                case OBJ_BYTES: free(((ObjBytes*)unreached)->data); break;
                case OBJ_FILE: {
                    ObjFile *f = (ObjFile*)unreached;
                    if (!f->closed && f->fp) fclose(f->fp);
                    break;
                }
                case OBJ_ENV: {
                    Env *e = (Env*)unreached;
                    free(e->names);
                    free(e->vals);
                    break;
                }
                case OBJ_RANGE: break;
            }
            free(unreached);
            vm.num_objects--;
        } else {
            (*obj)->marked = false;
            obj = &(*obj)->next;
        }
    }
    vm.max_objects = vm.num_objects * 2;
    if (vm.max_objects < 1024) vm.max_objects = 1024;
}

/* ---------- Value constructors ---------- */
Value v_null(void) { Value v = {0}; v.kind = V_NULL; return v; }
Value v_bool(bool b) { Value v = {0}; v.kind = V_BOOL; v.b = b; return v; }
Value v_int(long long i) { Value v = {0}; v.kind = V_INT; v.i = i; return v; }
Value v_float(double f) { Value v = {0}; v.kind = V_FLOAT; v.f = f; return v; }
Value v_strn(const char *s, int n) {
    ObjString *str = gc_alloc(sizeof(ObjString), OBJ_STRING);
    str->chars = malloc(n + 1); 
    if (!str->chars) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
    if (s) memcpy(str->chars, s, n); 
    else memset(str->chars, 0, n + 1);
    str->chars[n] = 0;
    str->len = n;
    Value v = {0}; v.kind = V_STR; v.str = str; return v;
}
Value v_str(const char *s) { 
    if (!s) return v_strn("", 0);
    return v_strn(s, (int)strlen(s)); 
}
Value v_list(void) {
    ObjList *l = gc_alloc(sizeof(ObjList), OBJ_LIST);
    l->cap = 8; l->len = 0; l->items = malloc(l->cap * sizeof(Value));
    if (!l->items) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
    Value v = {0}; v.kind = V_LIST; v.list = l; return v;
}
Value v_map(void) {
    ObjMap *m = gc_alloc(sizeof(ObjMap), OBJ_MAP);
    m->cap = 8; m->len = 0; m->entries = malloc(m->cap * sizeof(MapEntry));
    if (!m->entries) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
    Value v = {0}; v.kind = V_MAP; v.map = m; return v;
}
Value v_file(FILE *fp) {
    ObjFile *f = gc_alloc(sizeof(ObjFile), OBJ_FILE);
    f->fp = fp; f->closed = false;
    Value v = {0}; v.kind = V_FILE; v.file = f; return v;
}
Value v_range(long long start, long long end) {
    ObjRange *r = gc_alloc(sizeof(ObjRange), OBJ_RANGE);
    r->start = start; r->end = end;
    Value v = {0}; v.kind = V_RANGE; v.range = r; return v;
}
Value v_module(const char *name, ModuleEntry *entries, int len) {
    ObjModule *m = gc_alloc(sizeof(ObjModule), OBJ_MODULE);
    m->name = name;
    m->entries = entries;
    m->len = len;
    Value v = {0}; v.kind = V_MODULE; v.module = m; return v;
}
Value v_bytes(unsigned char *data, int len) {
    ObjBytes *b = gc_alloc(sizeof(ObjBytes), OBJ_BYTES);
    b->cap = len > 0 ? len : 8;
    b->len = len;
    b->data = malloc(b->cap);
    if (!b->data) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
    if (data && len > 0) memcpy(b->data, data, len);
    Value v = {0}; v.kind = V_BYTES; v.bytes = b; return v;
}
Value v_bytes_empty(void) { return v_bytes(NULL, 0); }

const char *v_typename(Value v) {
    switch (v.kind) {
        case V_NULL: return "null";
        case V_BOOL: return "bool";
        case V_INT: return "int";
        case V_FLOAT: return "float";
        case V_STR: return "str";
        case V_LIST: return "list";
        case V_MAP: return "map";
        case V_FN: return "fn";
        case V_NATIVE: return "native";
        case V_FILE: return "file";
        case V_RANGE: return "range";
        case V_MODULE: return "module";
        case V_BYTES: return "bytes";
    }
    return "?";
}

bool v_truthy(Value v) {
    switch (v.kind) {
        case V_NULL: return false;
        case V_BOOL: return v.b;
        case V_INT: return v.i != 0;
        case V_FLOAT: return v.f != 0.0;
        case V_STR: return v.str->chars[0] != 0;
        case V_LIST: return v.list->len > 0;
        case V_MAP: return v.map->len > 0;
        case V_FILE: return v.file->fp != NULL;
        case V_RANGE: return v.range->start < v.range->end;
        case V_MODULE: return true;
        case V_BYTES: return v.bytes->len > 0;
        default: return true;
    }
}

long long v_to_int(Value v) {
    switch (v.kind) {
        case V_INT: return v.i;
        case V_FLOAT: return (long long)v.f;
        case V_BOOL: return v.b;
        case V_STR: return atoll(v.str->chars);
        case V_NULL: return 0;
        case V_BYTES:
            if (v.bytes->len == 1) return v.bytes->data[0];
            fprintf(stderr, "lolli: cannot convert multi-byte Bytes to int\n"); exit(1);
        default: fprintf(stderr, "lolli: cannot convert %s to int\n", v_typename(v)); exit(1);
    }
}
double v_to_double(Value v) {
    switch (v.kind) {
        case V_INT: return (double)v.i;
        case V_FLOAT: return v.f;
        case V_BOOL: return v.b ? 1.0 : 0.0;
        case V_STR: return atof(v.str->chars);
        case V_NULL: return 0.0;
        case V_BYTES:
            if (v.bytes->len == 1) return (double)v.bytes->data[0];
            fprintf(stderr, "lolli: cannot convert multi-byte Bytes to float\n"); exit(1);
        default: fprintf(stderr, "lolli: cannot convert %s to float\n", v_typename(v)); exit(1);
    }
}
bool v_eq(Value a, Value b) {
    if (a.kind == V_INT   && b.kind == V_FLOAT) return (double)a.i == b.f;
    if (a.kind == V_FLOAT && b.kind == V_INT)   return a.f == (double)b.i;
    if (a.kind != b.kind) return false;
    switch (a.kind) {
        case V_NULL: return true;
        case V_BOOL: return a.b == b.b;
        case V_INT: return a.i == b.i;
        case V_FLOAT: return a.f == b.f;
        case V_STR: {
            const char *sa = a.str->chars ? a.str->chars : "";
            const char *sb = b.str->chars ? b.str->chars : "";
            return !strcmp(sa, sb);
        }
        case V_LIST: return a.list == b.list;
        case V_MAP: return a.map == b.map;
        case V_RANGE: return a.range == b.range;
        case V_MODULE: return a.module == b.module;
        case V_BYTES:
            if (a.bytes->len != b.bytes->len) return false;
            return memcmp(a.bytes->data, b.bytes->data, a.bytes->len) == 0;
        default: return false;
    }
}

void v_print(FILE *f, Value v) {
    switch (v.kind) {
        case V_NULL: fprintf(f, "null"); break;
        case V_BOOL: fprintf(f, v.b ? "true" : "false"); break;
        case V_INT: fprintf(f, "%lld", v.i); break;
        case V_FLOAT: fprintf(f, "%g", v.f); break;
        case V_STR: fprintf(f, "%s", v.str->chars ? v.str->chars : ""); break;
        case V_LIST:
            fprintf(f, "[");
            for (int i = 0; i < v.list->len; i++) {
                if (i) fprintf(f, ", ");
                v_print(f, v.list->items[i]);
            }
            fprintf(f, "]");
            break;
        case V_MAP:
            fprintf(f, "{");
            for (int i = 0; i < v.map->len; i++) {
                if (i) fprintf(f, ", ");
                v_print(f, v.map->entries[i].key);
                fprintf(f, ": ");
                v_print(f, v.map->entries[i].val);
            }
            fprintf(f, "}");
            break;
        case V_FN: fprintf(f, "<fn %s>", v.fn->name ? v.fn->name : "anonymous"); break;
        case V_NATIVE: fprintf(f, "<native %s>", v.native->name); break;
        case V_FILE: fprintf(f, "<file %s>", v.file->closed ? "closed" : "open"); break;
        case V_RANGE: fprintf(f, "%lld..%lld", v.range->start, v.range->end); break;
        case V_MODULE: fprintf(f, "<module %s>", v.module->name); break;
        case V_BYTES: fprintf(f, "<bytes len=%d>", v.bytes->len); break;
    }
}

char *v_to_string(Value v) {
    char *buf = NULL; size_t sz = 0;
    FILE *f = open_memstream(&buf, &sz);
    if (!f) { fprintf(stderr, "lolli: open_memstream failed\n"); exit(1); }
    v_print(f, v);
    fclose(f);
    return buf;
}

/* ---------- Env ---------- */
Env *env_new(Env *parent) {
    Env *e = gc_alloc(sizeof(Env), OBJ_ENV);
    e->parent = parent;
    return e;
}
Value *env_find(Env *e, const char *name) {
    for (Env *cur = e; cur; cur = cur->parent)
        for (int i = 0; i < cur->len; i++)
            if (!strcmp(cur->names[i], name)) return &cur->vals[i];
    return NULL;
}
void env_define(Env *e, const char *name, Value v) {
    if (e->len == e->cap) {
        e->cap = e->cap ? e->cap * 2 : 16;
        const char **new_names = realloc((void*)e->names, e->cap * sizeof(const char*));
        Value *new_vals = realloc(e->vals, e->cap * sizeof(Value));
        if (!new_names || !new_vals) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
        e->names = new_names;
        e->vals = new_vals;
    }
    e->names[e->len] = name;
    e->vals[e->len]  = v;
    e->len++;
}
void env_assign(Env *e, const char *name, Value v) {
    Value *slot = env_find(e, name);
    if (!slot) { fprintf(stderr, "lolli: assignment to undefined '%s'\n", name); exit(1); }
    *slot = v;
}

/* ---------- Map utils ---------- */
static void map_set(ObjMap *m, Value key, Value val) {
    for (int i = 0; i < m->len; i++) {
        if (v_eq(m->entries[i].key, key)) { m->entries[i].val = val; return; }
    }
    if (m->len == m->cap) {
        m->cap *= 2;
        MapEntry *new_entries = realloc(m->entries, m->cap * sizeof(MapEntry));
        if (!new_entries) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
        m->entries = new_entries;
    }
    m->entries[m->len].key = key;
    m->entries[m->len].val = val;
    m->len++;
}

static Value map_get(Value m, Value key) {
    if (m.kind != V_MAP) { fprintf(stderr, "lolli: not a map\n"); exit(1); }
    for (int i = 0; i < m.map->len; i++)
        if (v_eq(m.map->entries[i].key, key))
            return m.map->entries[i].val;
    return v_null();
}

/* ---------- Bytes helpers ---------- */
static void bytes_push_byte(ObjBytes *b, unsigned char v) {
    if (b->len >= b->cap) {
        b->cap = b->cap ? b->cap * 2 : 8;
        unsigned char *nd = realloc(b->data, b->cap);
        if (!nd) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
        b->data = nd;
    }
    b->data[b->len++] = v;
}

static Value bytes_to_hex(ObjBytes *b) {
    static const char hx[] = "0123456789ABCDEF";
    char *out = malloc(b->len * 2 + 1);
    if (!out) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
    for (int i = 0; i < b->len; i++) {
        out[i*2]   = hx[(b->data[i] >> 4) & 0xF];
        out[i*2+1] = hx[b->data[i] & 0xF];
    }
    out[b->len*2] = 0;
    Value v = v_strn(out, b->len * 2);
    free(out);
    return v;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ---------- JSON Parser ---------- */
static void jskip(JParser *j) {
    while (j->p && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
}

static Value jparse_string(JParser *j) {
    if (!j->p || *j->p != '"') return v_str(""); 
    j->p++; 
    const char *start = j->p;
    while (*j->p && *j->p != '"') {
        if (*j->p == '\\' && j->p[1] != '\0') j->p++;
        j->p++;
    }
    int len = (int)(j->p - start);
    Value v = v_strn(start, len);
    if (*j->p == '"') j->p++;
    return v;
}

static Value jparse_number(JParser *j) {
    char *end;
    long long i = strtoll(j->p, &end, 10);
    if (*end == '.' || *end == 'e' || *end == 'E') {
        double f = strtod(j->p, &end);
        j->p = end;
        return v_float(f);
    }
    j->p = end;
    return v_int(i);
}

static Value jparse_array(JParser *j) {
    j->p++; 
    Value list = v_list(); push_root(list);
    jskip(j);
    if (*j->p == ']') { j->p++; pop_root(); return list; }
    while (*j->p) {
        jskip(j);
        Value item = jparse_value(j); push_root(item);
        bi_push(NULL, (Value[]){list, item}, 2);
        pop_root();
        jskip(j);
        if (*j->p == ',') { j->p++; continue; }
        if (*j->p == ']') { j->p++; break; }
        break;
    }
    pop_root(); return list;
}

static Value jparse_object(JParser *j) {
    j->p++; 
    Value map = v_map(); push_root(map);
    jskip(j);
    if (*j->p == '}') { j->p++; pop_root(); return map; }
    while (*j->p) {
        jskip(j);
        Value key = jparse_string(j); push_root(key);
        jskip(j);
        if (*j->p == ':') j->p++;
        jskip(j);
        Value val = jparse_value(j); push_root(val);
        map_set(map.map, key, val);
        pop_root(); pop_root();
        jskip(j);
        if (*j->p == ',') { j->p++; continue; }
        if (*j->p == '}') { j->p++; break; }
        break;
    }
    pop_root(); return map;
}

static Value jparse_value(JParser *j) {
    jskip(j);
    if (*j->p == '"') return jparse_string(j);
    if (*j->p == '{') return jparse_object(j);
    if (*j->p == '[') return jparse_array(j);
    if (*j->p == 't' && strncmp(j->p, "true", 4) == 0) { j->p += 4; return v_bool(true); }
    if (*j->p == 'f' && strncmp(j->p, "false", 5) == 0) { j->p += 5; return v_bool(false); }
    if (*j->p == 'n' && strncmp(j->p, "null", 4) == 0) { j->p += 4; return v_null(); }
    return jparse_number(j);
}

static void json_stringify_val(Value v, FILE *f) {
    switch (v.kind) {
        case V_NULL: fprintf(f, "null"); break;
        case V_BOOL: fprintf(f, v.b ? "true" : "false"); break;
        case V_INT: fprintf(f, "%lld", v.i); break;
        case V_FLOAT: fprintf(f, "%g", v.f); break;
        case V_STR: {
            fprintf(f, "\"");
            if (v.str->chars) {
                for (char *c = v.str->chars; *c; c++) {
                    if (*c == '"' || *c == '\\') fprintf(f, "\\%c", *c);
                    else if (*c == '\n') fprintf(f, "\\n");
                    else if (*c == '\t') fprintf(f, "\\t");
                    else fputc(*c, f);
                }
            }
            fprintf(f, "\"");
            break;
        }
        case V_LIST:
            fprintf(f, "[");
            for (int i = 0; i < v.list->len; i++) {
                if (i) fprintf(f, ",");
                json_stringify_val(v.list->items[i], f);
            }
            fprintf(f, "]");
            break;
        case V_MAP:
            fprintf(f, "{");
            for (int i = 0; i < v.map->len; i++) {
                if (i) fprintf(f, ",");
                json_stringify_val(v.map->entries[i].key, f);
                fprintf(f, ":");
                json_stringify_val(v.map->entries[i].val, f);
            }
            fprintf(f, "}");
            break;
        default: fprintf(f, "null"); break;
    }
}

static Value bi_json_parse(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: json_parse(str)\n"); exit(1); }
    JParser j = { a[0].str->chars };
    return jparse_value(&j);
}

static Value bi_json_stringify(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) { fprintf(stderr, "lolli: json_stringify(val)\n"); exit(1); }
    char *buf = NULL; size_t sz = 0;
    FILE *f = open_memstream(&buf, &sz);
    json_stringify_val(a[0], f);
    fclose(f);
    Value res = v_str(buf);
    free(buf);
    return res;
}

/* ---------- Native: fs.* ---------- */
static Value bi_fs_exists(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: fs.exists(path)\n"); exit(1); }
    return v_bool(access(a[0].str->chars, F_OK) == 0);
}
static Value bi_fs_listdir(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: fs.listdir(path)\n"); exit(1); }
    DIR *d = opendir(a[0].str->chars);
    if (!d) return v_null();
    Value list = v_list(); push_root(list);
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        Value s = v_str(ent->d_name); push_root(s);
        bi_push(NULL, (Value[]){list, s}, 2);
        pop_root();
    }
    closedir(d);
    pop_root(); return list;
}
static Value bi_fs_stat(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: fs.stat(path)\n"); exit(1); }
    struct stat st;
    if (stat(a[0].str->chars, &st) != 0) return v_null();
    Value m = v_map(); push_root(m);
    map_set(m.map, v_str("size"), v_int(st.st_size));
    map_set(m.map, v_str("mtime"), v_int(st.st_mtime));
    map_set(m.map, v_str("is_dir"), v_bool(S_ISDIR(st.st_mode)));
    pop_root(); return m;
}
static Value bi_fs_remove(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: fs.remove(path)\n"); exit(1); }
    return v_bool(unlink(a[0].str->chars) == 0);
}
static Value bi_fs_mkdir(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: fs.mkdir(path)\n"); exit(1); }
    return v_bool(mkdir(a[0].str->chars, 0755) == 0);
}
static Value bi_fs_cwd(Env *e, Value *a, int n) {
    (void)e; (void)a; (void)n;
    char buf[4096];
    if (!getcwd(buf, sizeof buf)) return v_null();
    return v_str(buf);
}
static Value bi_fs_chdir(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: fs.chdir(path)\n"); exit(1); }
    return v_bool(chdir(a[0].str->chars) == 0);
}
static void fs_walk_rec(const char *path, Value *list) {
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        char full[4096];
        snprintf(full, sizeof full, "%s/%s", path, ent->d_name);
        Value s = v_str(full); push_root(s);
        bi_push(NULL, (Value[]){*list, s}, 2);
        pop_root();
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            fs_walk_rec(full, list);
        }
    }
    closedir(d);
}
static Value bi_fs_walk(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: fs.walk(path)\n"); exit(1); }
    Value list = v_list(); push_root(list);
    fs_walk_rec(a[0].str->chars, &list);
    pop_root(); return list;
}

/* ---------- Native: time.* ---------- */
static Value bi_time_now(Env *e, Value *a, int n) {
    (void)e; (void)a; (void)n;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return v_int((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}
static Value bi_time_sleep(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) { fprintf(stderr, "lolli: time.sleep(ms)\n"); exit(1); }
    long long ms = v_to_int(a[0]);
    if (ms > 0) {
        struct timespec ts;
        ts.tv_sec = ms / 1000;
        ts.tv_nsec = (ms % 1000) * 1000000L;
        nanosleep(&ts, NULL);
    }
    return v_null();
}

/* ---------- Native: math.* ---------- */
static Value bi_math_sqrt(Env *e, Value *a, int n) { (void)e; if (n != 1) exit(1); return v_float(sqrt(v_to_double(a[0]))); }
static Value bi_math_pow(Env *e, Value *a, int n) { (void)e; if (n != 2) exit(1); return v_float(pow(v_to_double(a[0]), v_to_double(a[1]))); }
static Value bi_math_sin(Env *e, Value *a, int n) { (void)e; if (n != 1) exit(1); return v_float(sin(v_to_double(a[0]))); }
static Value bi_math_cos(Env *e, Value *a, int n) { (void)e; if (n != 1) exit(1); return v_float(cos(v_to_double(a[0]))); }
static Value bi_math_tan(Env *e, Value *a, int n) { (void)e; if (n != 1) exit(1); return v_float(tan(v_to_double(a[0]))); }
static Value bi_math_floor(Env *e, Value *a, int n) { (void)e; if (n != 1) exit(1); return v_float(floor(v_to_double(a[0]))); }
static Value bi_math_ceil(Env *e, Value *a, int n) { (void)e; if (n != 1) exit(1); return v_float(ceil(v_to_double(a[0]))); }
static Value bi_math_round(Env *e, Value *a, int n) { (void)e; if (n != 1) exit(1); return v_float(round(v_to_double(a[0]))); }
static Value bi_math_abs(Env *e, Value *a, int n) { 
    (void)e; if (n != 1) exit(1); 
    if (a[0].kind == V_INT) return v_int(a[0].i < 0 ? -a[0].i : a[0].i);
    return v_float(fabs(v_to_double(a[0]))); 
}
static Value bi_math_random(Env *e, Value *a, int n) { (void)e; (void)a; (void)n; return v_float((double)rand() / RAND_MAX); }
static Value bi_math_random_int(Env *e, Value *a, int n) {
    (void)e; if (n != 2) exit(1);
    long long lo = v_to_int(a[0]), hi = v_to_int(a[1]);
    if (hi < lo) { long long t = lo; lo = hi; hi = t; }
    return v_int(lo + rand() % (hi - lo + 1));
}

/* ---------- Native: os.* ---------- */
static Value bi_os_getenv(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: os.getenv(name)\n"); exit(1); }
    const char *v = getenv(a[0].str->chars);
    return v ? v_str(v) : v_null();
}
static Value bi_os_exit(Env *e, Value *a, int n) {
    (void)e;
    exit((n >= 1) ? (int)v_to_int(a[0]) : 0);
    return v_null();
}

/* ---------- Native: process.* ---------- */
static Value bi_process_pid(Env *e, Value *a, int n) {
    (void)e; (void)a; (void)n;
    return v_int((long long)getpid());
}
static Value bi_process_kill(Env *e, Value *a, int n) {
    (void)e;
    if (n < 1) { fprintf(stderr, "lolli: process.kill(pid, [signal])\n"); exit(1); }
    int pid = (int)v_to_int(a[0]);
    int sig = (n >= 2) ? (int)v_to_int(a[1]) : 15;
    return v_bool(kill(pid, sig) == 0);
}
static unsigned long long read_total_cpu_jiffies(void) {
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return 0;
    unsigned long long total = 0, val;
    char buf[512];
    if (fgets(buf, sizeof buf, f)) {
        char *p = buf;
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
        while (*p && *p != '\n') {
            if (sscanf(p, "%llu", &val) != 1) break;
            total += val;
            while (*p && *p != ' ') p++;
            while (*p == ' ') p++;
        }
    }
    fclose(f);
    return total;
}
typedef struct {
    int pid;
    char name[256];
    char state;
    unsigned long long utime, stime;
    unsigned long long vsize;
    long rss;
} ProcStat;
static int read_proc_stat(int pid, ProcStat *out) {
    char path[128];
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[2048];
    if (!fgets(buf, sizeof buf, f)) { fclose(f); return 0; }
    fclose(f);
    char *rp = strrchr(buf, ')');
    if (!rp) return 0;
    char *lp = strchr(buf, '(');
    out->pid = atoi(buf);
    if (lp && rp > lp) {
        size_t nl = rp - lp - 1;
        if (nl >= sizeof out->name) nl = sizeof out->name - 1;
        memcpy(out->name, lp + 1, nl);
        out->name[nl] = 0;
    } else { strcpy(out->name, "?"); }
    char *p = rp + 2;
    if (*p) { out->state = *p; p++; while (*p == ' ') p++; }
    for (int i = 0; i < 10; i++) {
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
    }
    out->utime = strtoull(p, &p, 10);
    while (*p == ' ') p++;
    out->stime = strtoull(p, &p, 10);
    while (*p == ' ') p++;
    for (int i = 0; i < 7; i++) {
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
    }
    out->vsize = strtoull(p, &p, 10);
    while (*p == ' ') p++;
    out->rss = strtol(p, &p, 10);
    return 1;
}
static Value proc_to_map(ProcStat *ps, unsigned long long total) {
    if (total == 0) total = 1;
    unsigned long long ticks = ps->utime + ps->stime;
    double cpu_pct = (double)ticks * 100.0 / (double)total;
    long page_size = sysconf(_SC_PAGESIZE);
    long long mem_bytes = (long long)ps->rss * page_size;
    Value m = v_map(); push_root(m);
    map_set(m.map, v_str("pid"), v_int(ps->pid));
    map_set(m.map, v_str("name"), v_str(ps->name));
    char sstr[2] = { ps->state, 0 };
    map_set(m.map, v_str("state"), v_str(sstr));
    map_set(m.map, v_str("cpu_ticks"), v_int((long long)ticks));
    map_set(m.map, v_str("cpu"), v_float(cpu_pct));
    map_set(m.map, v_str("mem"), v_int(mem_bytes));
    map_set(m.map, v_str("vsize"), v_int((long long)ps->vsize));
    pop_root();
    return m;
}
static Value bi_process_list(Env *e, Value *a, int n) {
    (void)e; (void)a; (void)n;
    unsigned long long total = read_total_cpu_jiffies();
    Value lst = v_list(); push_root(lst);
    DIR *d = opendir("/proc");
    if (!d) { pop_root(); return lst; }
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        int pid = atoi(ent->d_name);
        ProcStat ps;
        if (!read_proc_stat(pid, &ps)) continue;
        Value m = proc_to_map(&ps, total); push_root(m);
        bi_push(NULL, (Value[]){lst, m}, 2);
        pop_root();
    }
    closedir(d);
    pop_root(); return lst;
}
static Value bi_process_info(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) { fprintf(stderr, "lolli: process.info(pid)\n"); exit(1); }
    int pid = (int)v_to_int(a[0]);
    ProcStat ps;
    if (!read_proc_stat(pid, &ps)) return v_null();
    unsigned long long total = read_total_cpu_jiffies();
    return proc_to_map(&ps, total);
}

/* ---------- Native: net.* ---------- */
static Value bi_net_scan_port(Env *e, Value *a, int n) {
    (void)e;
    if (n < 2 || n > 3) { fprintf(stderr, "lolli: net.scan_port(host, port, [timeout_ms])\n"); exit(1); }
    const char *host = a[0].str->chars;
    int port = (int)v_to_int(a[1]);
    int timeout_ms = (n == 3) ? (int)v_to_int(a[2]) : 1000;

    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof port_str, "%d", port);

    if (getaddrinfo(host, port_str, &hints, &res) != 0) return v_bool(false);

    int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0) { freeaddrinfo(res); return v_bool(false); }

    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    int result = connect(sock, res->ai_addr, res->ai_addrlen);
    bool opened = false;

    if (result == 0) {
        opened = true;
    } else if (errno == EINPROGRESS) {
        fd_set fdset;
        FD_ZERO(&fdset);
        FD_SET(sock, &fdset);
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        if (select(sock + 1, NULL, &fdset, NULL, &tv) > 0) {
            int so_error;
            socklen_t len = sizeof so_error;
            getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_error, &len);
            if (so_error == 0) opened = true;
        }
    }

    close(sock);
    freeaddrinfo(res);
    return v_bool(opened);
}

static Value bi_net_scan_range(Env *e, Value *a, int n) {
    (void)e;
    if (n < 3 || n > 4) { fprintf(stderr, "lolli: net.scan_range(host, start, end, [timeout_ms])\n"); exit(1); }
    int start = (int)v_to_int(a[1]);
    int end = (int)v_to_int(a[2]);
    int timeout_ms = (n == 4) ? (int)v_to_int(a[3]) : 200;

    Value lst = v_list(); push_root(lst);
    for (int p = start; p <= end; p++) {
        Value args[3] = { a[0], v_int(p), v_int(timeout_ms) };
        Value res = bi_net_scan_port(NULL, args, 3);
        if (res.b) {
            bi_push(NULL, (Value[]){lst, v_int(p)}, 2);
        }
    }
    pop_root(); return lst;
}

/* ---------- Native: http.* ---------- */
static Value bi_http_get(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: http.get(url)\n"); exit(1); }
    const char *url = a[0].str->chars;

    if (strncmp(url, "http://", 7) != 0) {
        fprintf(stderr, "lolli: only http:// supported (no https)\n"); exit(1);
    }
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    char host[256];
    char path[1024];
    int port = 80;

    if (!slash) {
        strncpy(host, p, sizeof host - 1); host[sizeof host - 1] = 0;
        strcpy(path, "/");
    } else {
        size_t hlen = slash - p;
        if (hlen >= sizeof host) hlen = sizeof host - 1;
        memcpy(host, p, hlen); host[hlen] = 0;
        strncpy(path, slash, sizeof path - 1); path[sizeof path - 1] = 0;
    }

    char *colon = strchr(host, ':');
    if (colon) {
        *colon = 0;
        port = atoi(colon + 1);
    }

    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof port_str, "%d", port);

    if (getaddrinfo(host, port_str, &hints, &res) != 0) return v_null();

    int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0) { freeaddrinfo(res); return v_null(); }

    if (connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
        close(sock); freeaddrinfo(res); return v_null();
    }
    freeaddrinfo(res);

    char request[2048];
    snprintf(request, sizeof request,
        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Loli/0.5\r\nConnection: close\r\n\r\n",
        path, host);
    send(sock, request, strlen(request), 0);

    char *response = NULL;
    size_t cap = 0, len = 0;
    char tmp[4096];
    ssize_t got;
    while ((got = recv(sock, tmp, sizeof tmp, 0)) > 0) {
        if (len + got + 1 > cap) {
            cap = (len + got + 1) * 2;
            char *nb = realloc(response, cap);
            if (!nb) { free(response); close(sock); return v_null(); }
            response = nb;
        }
        memcpy(response + len, tmp, got);
        len += got;
    }
    close(sock);
    if (!response) return v_null();
    response[len] = 0;

    char *body = strstr(response, "\r\n\r\n");
    if (!body) { Value v = v_str(response); free(response); return v; }
    body += 4;

    Value v = v_str(body);
    free(response);
    return v;
}

/* ---------- Native: input, ord, chr ---------- */
static Value bi_input(Env *e, Value *a, int n) {
    (void)e;
    if (n >= 1 && a[0].kind == V_STR) {
        fputs(a[0].str->chars, stdout);
        fflush(stdout);
    }
    char buf[4096];
    if (!fgets(buf, sizeof buf, stdin)) return v_null();
    size_t len = strlen(buf);
    while (len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r')) buf[--len] = 0;
    return v_str(buf);
}
static Value bi_ord(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR || a[0].str->len < 1) {
        fprintf(stderr, "lolli: ord(str) — нужна непустая строка\n"); exit(1);
    }
    return v_int((unsigned char)a[0].str->chars[0]);
}
static Value bi_chr(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) { fprintf(stderr, "lolli: chr(int)\n"); exit(1); }
    char buf[1] = { (char)v_to_int(a[0]) };
    return v_strn(buf, 1);
}

/* ---------- Native: bytes.* ---------- */
static Value bi_bytes_new(Env *e, Value *a, int n) {
    (void)e; (void)a; (void)n;
    return v_bytes_empty();
}
static Value bi_bytes_from_str(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: bytes.from_str(str)\n"); exit(1); }
    return v_bytes((unsigned char*)a[0].str->chars, a[0].str->len);
}
static Value bi_bytes_from_hex(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: bytes.from_hex(str)\n"); exit(1); }
    const char *s = a[0].str->chars;
    int sl = a[0].str->len;
    if (sl % 2 != 0) { fprintf(stderr, "lolli: hex string must have even length\n"); exit(1); }
    int out_len = sl / 2;
    unsigned char *out = malloc(out_len > 0 ? out_len : 1);
    if (!out) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
    for (int i = 0; i < out_len; i++) {
        int hi = hexval(s[i*2]);
        int lo = hexval(s[i*2+1]);
        if (hi < 0 || lo < 0) { fprintf(stderr, "lolli: invalid hex char\n"); free(out); exit(1); }
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    Value v = v_bytes(out, out_len);
    free(out);
    return v;
}
static Value bi_bytes_from_int(Env *e, Value *a, int n) {
    (void)e;
    if (n < 1 || n > 2) { fprintf(stderr, "lolli: bytes.from_int(n, [size])\n"); exit(1); }
    long long val = v_to_int(a[0]);
    int size = (n == 2) ? (int)v_to_int(a[1]) : 4;
    if (size < 1 || size > 8) { fprintf(stderr, "lolli: size must be 1..8\n"); exit(1); }
    unsigned char buf[8];
    for (int i = 0; i < size; i++) buf[i] = (unsigned char)((val >> (i*8)) & 0xFF);
    return v_bytes(buf, size);
}
static Value bi_bytes_to_int(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_BYTES) { fprintf(stderr, "lolli: bytes.to_int(bytes)\n"); exit(1); }
    if (a[0].bytes->len > 8) { fprintf(stderr, "lolli: bytes too long for int\n"); exit(1); }
    long long val = 0;
    for (int i = 0; i < a[0].bytes->len; i++)
        val |= ((long long)a[0].bytes->data[i]) << (i*8);
    return v_int(val);
}

/* ---------- Interpreter ---------- */
static Signal exec_block(Env *env, Node *block, Value *retval) {
    for (int i = 0; i < block->nitems; i++) {
        Signal s = exec_stmt(env, block->items[i], retval);
        if (s != SIG_NORMAL) return s;
    }
    return SIG_NORMAL;
}

static Value eval_bin(Env *env, Node *n) {
    if (n->op == T_DOTDOT) {
        Value l = eval(env, n->a); push_root(l);
        Value r = eval(env, n->b); push_root(r);
        Value res = v_range(v_to_int(l), v_to_int(r));
        pop_root(); pop_root();
        return res;
    }
    if (n->op == T_AND) {
        Value l = eval(env, n->a); push_root(l);
        Value res = v_bool(v_truthy(l) && v_truthy(eval(env, n->b)));
        pop_root(); return res;
    }
    if (n->op == T_OR) {
        Value l = eval(env, n->a); push_root(l);
        Value res = v_bool(v_truthy(l) || v_truthy(eval(env, n->b)));
        pop_root(); return res;
    }
    Value l = eval(env, n->a); push_root(l);
    Value r = eval(env, n->b); push_root(r);
    Value res = v_null();
    switch (n->op) {
        case T_PLUS:
            if (l.kind == V_BYTES && r.kind == V_BYTES) {
                int total = l.bytes->len + r.bytes->len;
                unsigned char *buf = malloc(total > 0 ? total : 1);
                if (!buf) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
                memcpy(buf, l.bytes->data, l.bytes->len);
                memcpy(buf + l.bytes->len, r.bytes->data, r.bytes->len);
                res = v_bytes(buf, total);
                free(buf);
                break;
            }
            if (l.kind == V_STR || r.kind == V_STR) {
                char *ls = v_to_string(l), *rs = v_to_string(r);
                size_t ln = strlen(ls), rn = strlen(rs);
                char *buf = malloc(ln + rn + 1);
                if (!buf) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
                memcpy(buf, ls, ln); memcpy(buf + ln, rs, rn); buf[ln+rn] = 0;
                free(ls); free(rs);
                res = v_str(buf); free(buf);
                break;
            }
            if (l.kind == V_FLOAT || r.kind == V_FLOAT) res = v_float(v_to_double(l) + v_to_double(r));
            else res = v_int(v_to_int(l) + v_to_int(r));
            break;
        case T_MINUS:
            if (l.kind == V_FLOAT || r.kind == V_FLOAT) res = v_float(v_to_double(l) - v_to_double(r));
            else res = v_int(v_to_int(l) - v_to_int(r));
            break;
        case T_STAR:
            if (l.kind == V_FLOAT || r.kind == V_FLOAT) res = v_float(v_to_double(l) * v_to_double(r));
            else res = v_int(v_to_int(l) * v_to_int(r));
            break;
        case T_SLASH: res = v_float(v_to_double(l) / v_to_double(r)); break;
        case T_PCT:   
            if (v_to_int(r) == 0) { fprintf(stderr, "lolli: division by zero\n"); exit(1); }
            res = v_int(v_to_int(l) % v_to_int(r)); 
            break;
        case T_EQ: res = v_bool(v_eq(l, r)); break;
        case T_NE: res = v_bool(!v_eq(l, r)); break;
        case T_LT: res = v_bool(v_to_double(l) <  v_to_double(r)); break;
        case T_LE: res = v_bool(v_to_double(l) <= v_to_double(r)); break;
        case T_GT: res = v_bool(v_to_double(l) >  v_to_double(r)); break;
        case T_GE: res = v_bool(v_to_double(l) >= v_to_double(r)); break;
        default: break;
    }
    pop_root(); pop_root();
    return res;
}

static Value eval_un(Env *env, Node *n) {
    Value v = eval(env, n->a); push_root(v);
    Value res = v_null();
    if (n->op == T_NOT)   res = v_bool(!v_truthy(v));
    else if (n->op == T_MINUS) res = v.kind == V_FLOAT ? v_float(-v.f) : v_int(-v_to_int(v));
    pop_root(); return res;
}

static Value call_value(Value f, Value *args, int nargs) {
    if (f.kind == V_NATIVE) return f.native->fn(NULL, args, nargs);
    if (f.kind == V_FN) {
        ObjFn *fn = f.fn;
        if (nargs != fn->nparams) {
            fprintf(stderr, "lolli: %s expects %d args, got %d\n", fn->name ? fn->name : "fn", fn->nparams, nargs);
            exit(1);
        }
        Env *call = env_new(fn->closure);
        Env *prev = vm.current_env; vm.current_env = call;
        for (int i = 0; i < nargs; i++) env_define(call, fn->params[i], args[i]);
        Value ret = v_null();
        exec_block(call, fn->body, &ret);
        vm.current_env = prev;
        return ret;
    }
    fprintf(stderr, "lolli: cannot call %s\n", v_typename(f)); exit(1);
}

static Value eval_call(Env *env, Node *n) {
    Value f = eval(env, n->a); push_root(f);
    int nargs = n->nitems;
    Value *args = NULL;
    if (nargs > 0) {
        args = malloc(nargs * sizeof(Value));
        if (!args) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
        for (int i = 0; i < nargs; i++) {
            args[i] = eval(env, n->items[i]);
            push_root(args[i]);
        }
    }
    Value r = call_value(f, args, nargs);
    if (nargs > 0) { for (int i = 0; i < nargs; i++) pop_root(); free(args); }
    pop_root(); return r;
}

static Value eval_method(Env *env, Node *n) {
    Value obj = eval(env, n->a); push_root(obj);
    int na = n->nitems;
    Value *args = NULL;
    if (na > 0) {
        args = malloc(na * sizeof(Value));
        if (!args) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
        for (int i = 0; i < na; i++) {
            args[i] = eval(env, n->items[i]);
            push_root(args[i]);
        }
    }
    Value res = v_null();
    
    if (obj.kind == V_MODULE) {
        ObjModule *mod = obj.module;
        for (int i = 0; i < mod->len; i++) {
            if (!strcmp(mod->entries[i].name, n->sval)) {
                Value r = mod->entries[i].fn(env, args, na);
                if (na > 0) { for (int j = 0; j < na; j++) pop_root(); free(args); }
                pop_root();
                return r;
            }
        }
        fprintf(stderr, "lolli: unknown module method '%s.%s'\n", mod->name, n->sval); exit(1);
    }

    if (obj.kind == V_BYTES) {
        ObjBytes *b = obj.bytes;
        if (!strcmp(n->sval, "len")) {
            res = v_int(b->len);
        } else if (!strcmp(n->sval, "to_hex")) {
            res = bytes_to_hex(b);
        } else if (!strcmp(n->sval, "to_str")) {
            res = v_strn((const char*)b->data, b->len);
        } else if (!strcmp(n->sval, "get")) {
            if (na != 1) { fprintf(stderr, "lolli: b.get(i)\n"); exit(1); }
            long long i = v_to_int(args[0]);
            if (i < 0 || i >= b->len) { fprintf(stderr, "lolli: index out of range\n"); exit(1); }
            res = v_int(b->data[i]);
        } else if (!strcmp(n->sval, "set")) {
            if (na != 2) { fprintf(stderr, "lolli: b.set(i, v)\n"); exit(1); }
            long long i = v_to_int(args[0]);
            if (i < 0 || i >= b->len) { fprintf(stderr, "lolli: index out of range\n"); exit(1); }
            b->data[i] = (unsigned char)(v_to_int(args[1]) & 0xFF);
            res = v_null();
        } else if (!strcmp(n->sval, "push")) {
            if (na != 1) { fprintf(stderr, "lolli: b.push(v)\n"); exit(1); }
            bytes_push_byte(b, (unsigned char)(v_to_int(args[0]) & 0xFF));
            res = v_null();
        } else if (!strcmp(n->sval, "slice")) {
            if (na < 1 || na > 2) { fprintf(stderr, "lolli: b.slice(start, [end])\n"); exit(1); }
            long long st = v_to_int(args[0]);
            long long en = (na == 2) ? v_to_int(args[1]) : b->len;
            if (st < 0) st = 0;
            if (en > b->len) en = b->len;
            if (en < st) en = st;
            res = v_bytes(b->data + st, (int)(en - st));
        } else if (!strcmp(n->sval, "concat")) {
            if (na != 1 || args[0].kind != V_BYTES) { fprintf(stderr, "lolli: b.concat(other)\n"); exit(1); }
            int total = b->len + args[0].bytes->len;
            unsigned char *buf = malloc(total > 0 ? total : 1);
            if (!buf) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
            memcpy(buf, b->data, b->len);
            memcpy(buf + b->len, args[0].bytes->data, args[0].bytes->len);
            res = v_bytes(buf, total);
            free(buf);
        } else { fprintf(stderr, "lolli: unknown bytes method '%s'\n", n->sval); exit(1); }
    } else if (obj.kind == V_LIST) {
        if (!strcmp(n->sval, "push")) {
            if (na != 1) { fprintf(stderr, "lolli: push expects 1 arg\n"); exit(1); }
            bi_push(NULL, (Value[]){obj, args[0]}, 2);
        } else if (!strcmp(n->sval, "len")) {
            res = v_int(obj.list->len);
        } else if (!strcmp(n->sval, "pop")) {
            if (obj.list->len == 0) res = v_null();
            else res = obj.list->items[--obj.list->len];
        } else { fprintf(stderr, "lolli: unknown list method '%s'\n", n->sval); exit(1); }
    } else if (obj.kind == V_STR) {
        const char *s = obj.str->chars;
        if (!strcmp(n->sval, "len")) {
            res = v_int(obj.str->len);
        } else if (!strcmp(n->sval, "slice")) {
            if (na < 1 || na > 2) { fprintf(stderr, "lolli: slice(start, [end])\n"); exit(1); }
            long long st = v_to_int(args[0]);
            long long en = (na == 2) ? v_to_int(args[1]) : obj.str->len;
            if (st < 0) st = 0;
            if (en > obj.str->len) en = obj.str->len;
            if (en < st) en = st;
            res = v_strn(s + st, (int)(en - st));
        } else if (!strcmp(n->sval, "split")) {
            if (na != 1 || args[0].kind != V_STR) { fprintf(stderr, "lolli: split(str)\n"); exit(1); }
            Value lst = v_list(); push_root(lst);
            const char *delim = args[0].str->chars;
            size_t delim_len = strlen(delim);
            if (delim_len == 0) {
                bi_push(NULL, (Value[]){lst, obj}, 2);
            } else {
                const char *start = s;
                const char *match;
                while ((match = strstr(start, delim)) != NULL) {
                    Value piece = v_strn(start, (int)(match - start)); push_root(piece);
                    bi_push(NULL, (Value[]){lst, piece}, 2);
                    pop_root();
                    start = match + delim_len;
                }
                Value piece = v_str(start); push_root(piece);
                bi_push(NULL, (Value[]){lst, piece}, 2);
                pop_root();
            }
            res = lst; pop_root();
        } else if (!strcmp(n->sval, "contains")) {
            if (na != 1 || args[0].kind != V_STR) { fprintf(stderr, "lolli: contains(sub)\n"); exit(1); }
            res = v_bool(strstr(s, args[0].str->chars) != NULL);
        } else if (!strcmp(n->sval, "find")) {
            if (na != 1 || args[0].kind != V_STR) { fprintf(stderr, "lolli: find(sub)\n"); exit(1); }
            const char *p = strstr(s, args[0].str->chars);
            res = v_int(p ? (long long)(p - s) : -1);
        } else if (!strcmp(n->sval, "starts_with")) {
            if (na != 1 || args[0].kind != V_STR) { fprintf(stderr, "lolli: starts_with(sub)\n"); exit(1); }
            size_t pl = strlen(args[0].str->chars);
            res = v_bool(strncmp(s, args[0].str->chars, pl) == 0);
        } else if (!strcmp(n->sval, "ends_with")) {
            if (na != 1 || args[0].kind != V_STR) { fprintf(stderr, "lolli: ends_with(sub)\n"); exit(1); }
            size_t sl = strlen(s), pl = strlen(args[0].str->chars);
            if (pl > sl) res = v_bool(false);
            else res = v_bool(strcmp(s + sl - pl, args[0].str->chars) == 0);
        } else if (!strcmp(n->sval, "upper")) {
            char *c = strdup(s);
            for (char *p = c; *p; p++) *p = toupper((unsigned char)*p);
            res = v_str(c); free(c);
        } else if (!strcmp(n->sval, "lower")) {
            char *c = strdup(s);
            for (char *p = c; *p; p++) *p = tolower((unsigned char)*p);
            res = v_str(c); free(c);
        } else if (!strcmp(n->sval, "trim")) {
            const char *start = s;
            while (*start && isspace((unsigned char)*start)) start++;
            const char *end = start + strlen(start);
            while (end > start && isspace((unsigned char)end[-1])) end--;
            res = v_strn(start, (int)(end - start));
        } else if (!strcmp(n->sval, "replace")) {
            if (na != 2 || args[0].kind != V_STR || args[1].kind != V_STR) { fprintf(stderr, "lolli: replace(old, new)\n"); exit(1); }
            const char *needle = args[0].str->chars;
            const char *repl = args[1].str->chars;
            size_t nl = strlen(needle), rl = strlen(repl);
            if (nl == 0) { res = v_str(s); }
            else {
                char *buf = NULL; size_t cap = 0;
                FILE *mem = open_memstream(&buf, &cap);
                const char *cur = s;
                const char *p;
                while ((p = strstr(cur, needle)) != NULL) {
                    fwrite(cur, 1, p - cur, mem);
                    fwrite(repl, 1, rl, mem);
                    cur = p + nl;
                }
                fputs(cur, mem);
                fclose(mem);
                res = v_str(buf); free(buf);
            }
        } else { fprintf(stderr, "lolli: unknown str method '%s'\n", n->sval); exit(1); }
    } else if (obj.kind == V_FILE) {
        if (obj.file->closed) { fprintf(stderr, "lolli: file is closed\n"); exit(1); }
        if (!strcmp(n->sval, "read")) {
            fseek(obj.file->fp, 0, SEEK_END); long sz = ftell(obj.file->fp); fseek(obj.file->fp, 0, SEEK_SET);
            char *buf = malloc(sz + 1);
            if (!buf) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
            if (fread(buf, 1, sz, obj.file->fp) != (size_t)sz) {}
            buf[sz] = 0; res = v_str(buf); free(buf);
        } else if (!strcmp(n->sval, "readline")) {
            char buf[4096];
            if (!fgets(buf, sizeof buf, obj.file->fp)) res = v_null();
            else {
                size_t len = strlen(buf);
                while (len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r')) buf[--len] = 0;
                res = v_str(buf);
            }
        } else if (!strcmp(n->sval, "size")) {
            long cur = ftell(obj.file->fp);
            fseek(obj.file->fp, 0, SEEK_END);
            long sz = ftell(obj.file->fp);
            fseek(obj.file->fp, cur, SEEK_SET);
            res = v_int(sz);
        } else if (!strcmp(n->sval, "write")) {
            if (na != 1 || args[0].kind != V_STR) { fprintf(stderr, "lolli: write expects 1 string arg\n"); exit(1); }
            fwrite(args[0].str->chars, 1, args[0].str->len, obj.file->fp);
            res = v_null();
        } else if (!strcmp(n->sval, "seek")) {
            if (na < 1) { fprintf(stderr, "lolli: seek(offset, [whence])\n"); exit(1); }
            long off = (long)v_to_int(args[0]);
            int wh = (na >= 2) ? (int)v_to_int(args[1]) : 0;
            res = v_bool(fseek(obj.file->fp, off, wh) == 0);
        } else if (!strcmp(n->sval, "tell")) {
            res = v_int((long long)ftell(obj.file->fp));
        } else if (!strcmp(n->sval, "read_chunk")) {
            if (na != 1) { fprintf(stderr, "lolli: read_chunk(n)\n"); exit(1); }
            long nn = (long)v_to_int(args[0]);
            if (nn <= 0) { res = v_str(""); }
            else {
                char *buf = malloc(nn);
                if (!buf) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
                size_t got = fread(buf, 1, nn, obj.file->fp);
                res = v_strn(buf, (int)got);
                free(buf);
            }
        } else if (!strcmp(n->sval, "read_byte")) {
            int c = fgetc(obj.file->fp);
            if (c == EOF) res = v_null();
            else res = v_int(c);
        } else if (!strcmp(n->sval, "read_bytes")) {
            if (na != 1) { fprintf(stderr, "lolli: read_bytes(n)\n"); exit(1); }
            long nn = (long)v_to_int(args[0]);
            if (nn <= 0) { res = v_bytes_empty(); }
            else {
                unsigned char *buf = malloc(nn);
                if (!buf) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
                size_t got = fread(buf, 1, nn, obj.file->fp);
                res = v_bytes(buf, (int)got);
                free(buf);
            }
        } else if (!strcmp(n->sval, "write_bytes")) {
            if (na != 1 || args[0].kind != V_BYTES) { fprintf(stderr, "lolli: write_bytes(b)\n"); exit(1); }
            fwrite(args[0].bytes->data, 1, args[0].bytes->len, obj.file->fp);
            res = v_null();
        } else if (!strcmp(n->sval, "close")) {
            fclose(obj.file->fp); obj.file->fp = NULL; obj.file->closed = true; res = v_null();
        } else { fprintf(stderr, "lolli: unknown file method '%s'\n", n->sval); exit(1); }
    } else {
        fprintf(stderr, "lolli: cannot call method '%s' on %s\n", n->sval, v_typename(obj)); exit(1);
    }
    if (na > 0) { for (int i = 0; i < na; i++) pop_root(); free(args); }
    pop_root(); return res;
}

static Value eval(Env *env, Node *n) {
    if (vm.num_objects > vm.max_objects) gc_collect();
    switch (n->kind) {
        case N_NULL: return v_null();
        case N_BOOL: return v_bool(n->ival != 0);
        case N_INT:  return v_int(n->ival);
        case N_FLOAT: return v_float(n->fval);
        case N_STR:  return v_str(n->sval);
        case N_IDENT: {
            Value *v = env_find(env, n->sval);
            if (!v) { fprintf(stderr, "lolli: undefined variable '%s'\n", n->sval); exit(1); }
            return *v;
        }
        case N_LIST: {
            Value lst = v_list(); push_root(lst);
            for (int i = 0; i < n->nitems; i++) {
                Value item = eval(env, n->items[i]); push_root(item);
                bi_push(NULL, (Value[]){lst, item}, 2);
                pop_root();
            }
            pop_root(); return lst;
        }
        case N_MAP: {
            Value m = v_map(); push_root(m);
            for (int i = 0; i < n->nitems; i++) {
                Value k = eval(env, n->items[i]); push_root(k);
                Value v = eval(env, n->vals[i]); push_root(v);
                map_set(m.map, k, v);
                pop_root(); pop_root();
            }
            pop_root(); return m;
        }
        case N_BIN: return eval_bin(env, n);
        case N_UN:  return eval_un(env, n);
        case N_CALL: return eval_call(env, n);
        case N_METHOD: return eval_method(env, n);
        case N_INDEX: {
            Value c = eval(env, n->a); push_root(c);
            Value ix = eval(env, n->b); push_root(ix);
            Value res = v_null();
            if (c.kind == V_LIST) {
                long long i = v_to_int(ix);
                if (i < 0 || i >= c.list->len) { fprintf(stderr, "lolli: index out of range\n"); exit(1); }
                res = c.list->items[i];
            } else if (c.kind == V_MAP) {
                res = map_get(c, ix);
            } else if (c.kind == V_STR) {
                long long i = v_to_int(ix);
                long long ln = (long long)strlen(c.str->chars);
                if (i < 0 || i >= ln) { fprintf(stderr, "lolli: index out of range\n"); exit(1); }
                char buf[2] = { c.str->chars[i], 0 };
                res = v_str(buf);
            } else if (c.kind == V_BYTES) {
                long long i = v_to_int(ix);
                if (i < 0 || i >= c.bytes->len) { fprintf(stderr, "lolli: index out of range\n"); exit(1); }
                res = v_int(c.bytes->data[i]);
            } else {
                fprintf(stderr, "lolli: cannot index %s\n", v_typename(c)); exit(1);
            }
            pop_root(); pop_root(); return res;
        }
        case N_FN: {
            ObjFn *f = gc_alloc(sizeof(ObjFn), OBJ_FN);
            f->name = n->sval; f->params = n->params; f->nparams = n->nparams;
            f->body = n->a; f->closure = env;
            Value v = {0}; v.kind = V_FN; v.fn = f; return v;
        }
        default:
            fprintf(stderr, "lolli: unsupported expr kind %d\n", n->kind); exit(1);
    }
}

static Signal exec_stmt(Env *env, Node *n, Value *retval) {
    if (vm.num_objects > vm.max_objects) gc_collect();
    switch (n->kind) {
        case N_IMPORT: {
            FILE *f = fopen(n->sval, "rb");
            if (!f) { fprintf(stderr, "lolli: cannot import '%s'\n", n->sval); exit(1); }
            fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
            char *buf = malloc(sz + 1);
            if (!buf) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
            if (fread(buf, 1, sz, f) != (size_t)sz) {}
            buf[sz] = 0; fclose(f);
            
            Arena *a = arena_new();
            LexResult lr = lolli_lex(a, buf);
            Node *prog = lolli_parse(a, lr.toks, lr.ntok);
            Env *prev = vm.current_env;
            vm.current_env = vm.global_env;
            exec_block(vm.global_env, prog, retval);
            vm.current_env = prev;
            free(buf);
            return SIG_NORMAL;
        }
        case N_LET: {
            Value v = eval(env, n->a); push_root(v);
            env_define(env, n->sval, v); pop_root();
            return SIG_NORMAL;
        }
        case N_ASSIGN: {
            Value v = eval(env, n->b); push_root(v);
            if (n->a->kind == N_IDENT) {
                env_assign(env, n->a->sval, v);
            } else if (n->a->kind == N_INDEX) {
                Value c = eval(env, n->a->a); push_root(c);
                Value ix = eval(env, n->a->b); push_root(ix);
                if (c.kind == V_LIST) {
                    long long i = v_to_int(ix);
                    if (i < 0 || i >= c.list->len) { fprintf(stderr, "lolli: index out of range\n"); exit(1); }
                    c.list->items[i] = v;
                } else if (c.kind == V_MAP) {
                    map_set(c.map, ix, v);
                } else if (c.kind == V_BYTES) {
                    long long i = v_to_int(ix);
                    if (i < 0 || i >= c.bytes->len) { fprintf(stderr, "lolli: index out of range\n"); exit(1); }
                    c.bytes->data[i] = (unsigned char)(v_to_int(v) & 0xFF);
                } else {
                    fprintf(stderr, "lolli: cannot assign to index of %s\n", v_typename(c)); exit(1);
                }
                pop_root(); pop_root();
            } else {
                fprintf(stderr, "lolli: invalid assignment target\n"); exit(1);
            }
            pop_root();
            return SIG_NORMAL;
        }
        case N_EXPR_STMT: (void)eval(env, n->a); return SIG_NORMAL;
        case N_IF: {
            Value cond = eval(env, n->a); push_root(cond);
            bool t = v_truthy(cond);
            pop_root();
            if (t) return exec_stmt(env, n->b, retval);
            if (n->c) return exec_stmt(env, n->c, retval);
            return SIG_NORMAL;
        }
        case N_WHILE:
            while (1) {
                Value cond = eval(env, n->a); push_root(cond);
                bool t = v_truthy(cond);
                pop_root();
                if (!t) break;
                Signal s = exec_stmt(env, n->b, retval);
                if (s == SIG_BREAK) break;
                if (s == SIG_CONTINUE) continue;
                if (s == SIG_RETURN) return SIG_RETURN;
            }
            return SIG_NORMAL;
        case N_FOR: {
            Value it = eval(env, n->a); push_root(it);
            if (it.kind == V_RANGE) {
                for (long long i = it.range->start; i < it.range->end; i++) {
                    Env *loop = env_new(env);
                    Env *prev = vm.current_env; vm.current_env = loop;
                    env_define(loop, n->sval, v_int(i));
                    Signal s = exec_stmt(loop, n->b, retval);
                    vm.current_env = prev;
                    if (s == SIG_BREAK) break;
                    if (s == SIG_CONTINUE) continue;
                    if (s == SIG_RETURN) { pop_root(); return SIG_RETURN; }
                }
                pop_root(); return SIG_NORMAL;
            }
            if (it.kind == V_LIST) {
                for (int i = 0; i < it.list->len; i++) {
                    Env *loop = env_new(env);
                    Env *prev = vm.current_env; vm.current_env = loop;
                    env_define(loop, n->sval, it.list->items[i]);
                    Signal s = exec_stmt(loop, n->b, retval);
                    vm.current_env = prev;
                    if (s == SIG_BREAK) break;
                    if (s == SIG_CONTINUE) continue;
                    if (s == SIG_RETURN) { pop_root(); return SIG_RETURN; }
                }
                pop_root(); return SIG_NORMAL;
            }
            if (it.kind == V_MAP) {
                for (int i = 0; i < it.map->len; i++) {
                    Env *loop = env_new(env);
                    Env *prev = vm.current_env; vm.current_env = loop;
                    env_define(loop, n->sval, it.map->entries[i].key);
                    Signal s = exec_stmt(loop, n->b, retval);
                    vm.current_env = prev;
                    if (s == SIG_BREAK) break;
                    if (s == SIG_CONTINUE) continue;
                    if (s == SIG_RETURN) { pop_root(); return SIG_RETURN; }
                }
                pop_root(); return SIG_NORMAL;
            }
            if (it.kind == V_STR) {
                for (char *c = it.str->chars; *c; c++) {
                    char buf[2] = { *c, 0 };
                    Env *loop = env_new(env);
                    Env *prev = vm.current_env; vm.current_env = loop;
                    env_define(loop, n->sval, v_str(buf));
                    Signal s = exec_stmt(loop, n->b, retval);
                    vm.current_env = prev;
                    if (s == SIG_BREAK) break;
                    if (s == SIG_CONTINUE) continue;
                    if (s == SIG_RETURN) { pop_root(); return SIG_RETURN; }
                }
                pop_root(); return SIG_NORMAL;
            }
            if (it.kind == V_BYTES) {
                for (int i = 0; i < it.bytes->len; i++) {
                    Env *loop = env_new(env);
                    Env *prev = vm.current_env; vm.current_env = loop;
                    env_define(loop, n->sval, v_int(it.bytes->data[i]));
                    Signal s = exec_stmt(loop, n->b, retval);
                    vm.current_env = prev;
                    if (s == SIG_BREAK) break;
                    if (s == SIG_CONTINUE) continue;
                    if (s == SIG_RETURN) { pop_root(); return SIG_RETURN; }
                }
                pop_root(); return SIG_NORMAL;
            }
            fprintf(stderr, "lolli: cannot iterate over %s\n", v_typename(it)); exit(1);
        }
        case N_MATCH: {
            Value target = eval(env, n->a); push_root(target);
            Signal result = SIG_NORMAL;
            for (int i = 0; i < n->nitems; i++) {
                Node *case_node = n->items[i];
                bool matched = false;
                if (case_node == NULL) {
                    matched = true;
                } else {
                    Value cv = eval(env, case_node); push_root(cv);
                    matched = v_eq(target, cv);
                    pop_root();
                }
                if (matched) {
                    result = exec_stmt(env, n->vals[i], retval);
                    break;
                }
            }
            pop_root();
            return result;
        }
        case N_RETURN:
            *retval = n->a ? eval(env, n->a) : v_null();
            return SIG_RETURN;
        case N_BREAK: return SIG_BREAK;
        case N_CONTINUE: return SIG_CONTINUE;
        case N_USE: {
            Value res = eval(env, n->a); push_root(res);
            Env *inner = env_new(env);
            Env *prev = vm.current_env; vm.current_env = inner;
            env_define(inner, n->sval, res);
            Signal s = exec_stmt(inner, n->b, retval);
            vm.current_env = prev;
            if (res.kind == V_FILE && !res.file->closed) {
                fclose(res.file->fp); res.file->fp = NULL; res.file->closed = true;
            }
            pop_root(); return s;
        }
        case N_BLOCK: {
            Env *inner = env_new(env);
            Env *prev = vm.current_env; vm.current_env = inner;
            Signal s = exec_block(inner, n, retval);
            vm.current_env = prev;
            return s;
        }
        default:
            fprintf(stderr, "lolli: unsupported statement kind %d\n", n->kind); exit(1);
    }
}

/* ---------- Builtins ---------- */
static Value bi_print(Env *e, Value *a, int n) {
    (void)e; for (int i = 0; i < n; i++) { if (i) fputc(' ', stdout); v_print(stdout, a[i]); }
    fputc('\n', stdout); return v_null();
}
static Value bi_eprintln(Env *e, Value *a, int n) {
    (void)e; for (int i = 0; i < n; i++) { if (i) fputc(' ', stderr); v_print(stderr, a[i]); }
    fputc('\n', stderr); return v_null();
}
static Value bi_len(Env *e, Value *a, int n) {
    (void)e; if (n != 1) { fprintf(stderr, "lolli: len(x)\n"); exit(1); }
    if (a[0].kind == V_STR)  return v_int(a[0].str->len);
    if (a[0].kind == V_LIST) return v_int(a[0].list->len);
    if (a[0].kind == V_MAP)  return v_int(a[0].map->len);
    if (a[0].kind == V_BYTES) return v_int(a[0].bytes->len);
    fprintf(stderr, "lolli: len() on %s\n", v_typename(a[0])); exit(1);
}
static Value bi_str(Env *e, Value *a, int n) {
    (void)e; if (n != 1) { fprintf(stderr, "lolli: str(x)\n"); exit(1); }
    if (a[0].kind == V_BYTES) return bytes_to_hex(a[0].bytes);
    char *s = v_to_string(a[0]); Value res = v_str(s); free(s); return res;
}
static Value bi_int(Env *e, Value *a, int n) {
    (void)e; if (n != 1) { fprintf(stderr, "lolli: int(x)\n"); exit(1); }
    return v_int(v_to_int(a[0]));
}
static Value bi_push(Env *e, Value *a, int n) {
    (void)e; if (n != 2) { fprintf(stderr, "lolli: push(list, x)\n"); exit(1); }
    if (a[0].kind == V_LIST) {
        ObjList *l = a[0].list;
        if (l->len == l->cap) {
            l->cap = l->cap ? l->cap * 2 : 8;
            Value *new_items = realloc(l->items, l->cap * sizeof(Value));
            if (!new_items) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
            l->items = new_items;
        }
        l->items[l->len++] = a[1];
    } else if (a[0].kind == V_BYTES) {
        bytes_push_byte(a[0].bytes, (unsigned char)(v_to_int(a[1]) & 0xFF));
    } else {
        fprintf(stderr, "lolli: push() on %s\n", v_typename(a[0])); exit(1);
    }
    return v_null();
}
static Value bi_read_file(Env *e, Value *a, int n) {
    (void)e; if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: read_file(path)\n"); exit(1); }
    FILE *f = fopen(a[0].str->chars, "rb");
    if (!f) { fprintf(stderr, "lolli: cannot open %s\n", a[0].str->chars); exit(1); }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    char *buf = malloc(sz + 1);
    if (!buf) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
    if (fread(buf, 1, sz, f) != (size_t)sz) {}
    buf[sz] = 0; fclose(f);
    Value v = v_str(buf); free(buf); return v;
}
static Value bi_write_file(Env *e, Value *a, int n) {
    (void)e; if (n != 2 || a[0].kind != V_STR) { fprintf(stderr, "lolli: write_file(path, data)\n"); exit(1); }
    FILE *f = fopen(a[0].str->chars, "wb");
    if (!f) { fprintf(stderr, "lolli: cannot write %s\n", a[0].str->chars); exit(1); }
    if (a[1].kind == V_BYTES) {
        fwrite(a[1].bytes->data, 1, a[1].bytes->len, f);
    } else if (a[1].kind == V_STR) {
        fwrite(a[1].str->chars, 1, a[1].str->len, f);
    } else {
        fclose(f);
        fprintf(stderr, "lolli: write_file(path, str|bytes)\n"); exit(1);
    }
    fclose(f);
    return v_null();
}
static Value bi_run(Env *e, Value *a, int n) {
    (void)e; if (n != 1 || a[0].kind != V_STR) { fprintf(stderr, "lolli: run(cmd)\n"); exit(1); }
    FILE *f = popen(a[0].str->chars, "r");
    if (!f) { fprintf(stderr, "lolli: popen failed\n"); exit(1); }
    char *buf = NULL; size_t cap = 0, len = 0; char tmp[4096]; size_t got;
    while ((got = fread(tmp, 1, sizeof tmp, f)) > 0) {
        if (len + got + 1 > cap) { cap = (len + got + 1) * 2; char *nb = realloc(buf, cap); if (!nb) { fprintf(stderr, "lolli: OOM\n"); exit(1); } buf = nb; }
        memcpy(buf + len, tmp, got); len += got;
    }
    pclose(f); if (!buf) { buf = malloc(1); if (!buf) { fprintf(stderr, "lolli: OOM\n"); exit(1); } } buf[len] = 0;
    Value v = v_str(buf); free(buf); return v;
}
static Value bi_open(Env *e, Value *a, int n) {
    (void)e; if (n != 2 || a[0].kind != V_STR || a[1].kind != V_STR) { fprintf(stderr, "lolli: open(path, mode)\n"); exit(1); }
    FILE *fp = fopen(a[0].str->chars, a[1].str->chars);
    if (!fp) { fprintf(stderr, "lolli: cannot open %s\n", a[0].str->chars); exit(1); }
    return v_file(fp);
}
static Value bi_gc(Env *e, Value *a, int n) { (void)e; (void)a; (void)n; gc_collect(); return v_null(); }

/* ---------- ЭТАП 5: thread.spawn / thread.join (через fork) ---------- */
static Value bi_thread_spawn(Env *e, Value *a, int n) {
    (void)e;
    if (n < 1 || a[0].kind != V_STR) {
        fprintf(stderr, "lolli: thread.spawn(fn_name, [args...])\n"); exit(1);
    }
    const char *fname = a[0].str->chars;

    // Ищем функцию в текущем окружении (включая глобальное)
    Value *fv = env_find(vm.current_env, fname);
    if (!fv || fv->kind != V_FN) {
        fprintf(stderr, "lolli: thread.spawn: no function '%s'\n", fname); exit(1);
    }

    int pipefd[2];
    if (pipe(pipefd) < 0) { fprintf(stderr, "lolli: pipe failed\n"); exit(1); }

    int nargs = n - 1;
    Value *args = NULL;
    if (nargs > 0) {
        args = malloc(nargs * sizeof(Value));
        if (!args) { close(pipefd[0]); close(pipefd[1]); exit(1); }
        for (int i = 0; i < nargs; i++) args[i] = a[i+1];
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]); close(pipefd[1]); free(args); exit(1);
    }

    if (pid == 0) {
        // === Ребёнок ===
        close(pipefd[0]);
        Value result = call_value(*fv, args, nargs);

        // Сериализуем в JSON и пишем в pipe
        char *json = NULL; size_t sz = 0;
        FILE *f = open_memstream(&json, &sz);
        json_stringify_val(result, f);
        fclose(f);

        if (json) {
            size_t jlen = strlen(json);
            size_t written = 0;
            while (written < jlen) {
                ssize_t w = write(pipefd[1], json + written, jlen - written);
                if (w <= 0) break;
                written += w;
            }
            free(json);
        }
        close(pipefd[1]);
        _exit(0);
    }

    // === Родитель ===
    close(pipefd[1]);
    free(args);

    Value m = v_map(); push_root(m);
    map_set(m.map, v_str("pid"), v_int(pid));
    map_set(m.map, v_str("fd"), v_int(pipefd[0]));
    pop_root();
    return m;
}

static Value bi_thread_join(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_MAP) {
        fprintf(stderr, "lolli: thread.join(thread_handle)\n"); exit(1);
    }
    Value pid_v = map_get(a[0], v_str("pid"));
    Value fd_v  = map_get(a[0], v_str("fd"));
    if (pid_v.kind != V_INT || fd_v.kind != V_INT) {
        fprintf(stderr, "lolli: thread.join: invalid handle\n"); exit(1);
    }
    int pid = (int)v_to_int(pid_v);
    int fd  = (int)v_to_int(fd_v);

    // Читаем всё из pipe
    char *buf = NULL; size_t cap = 0, len = 0;
    char tmp[4096]; ssize_t got;
    while ((got = read(fd, tmp, sizeof tmp)) > 0) {
        if (len + got + 1 > cap) {
            cap = (len + got + 1) * 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); close(fd); waitpid(pid, NULL, 0); exit(1); }
            buf = nb;
        }
        memcpy(buf + len, tmp, got);
        len += got;
    }
    close(fd);
    int status = 0;
    waitpid(pid, &status, 0);

    if (!buf) return v_null();
    buf[len] = 0;

    // Парсим JSON обратно в Value
    JParser j = { buf };
    Value result = jparse_value(&j);
    free(buf);
    return result;
}

/* ---------- Modules ---------- */
static ModuleEntry fs_entries[] = {
    {"exists", 1, bi_fs_exists},
    {"listdir", 1, bi_fs_listdir},
    {"stat", 1, bi_fs_stat},
    {"remove", 1, bi_fs_remove},
    {"mkdir", 1, bi_fs_mkdir},
    {"cwd", 0, bi_fs_cwd},
    {"chdir", 1, bi_fs_chdir},
    {"walk", 1, bi_fs_walk},
};
static ModuleEntry time_entries[] = {
    {"now", 0, bi_time_now},
    {"sleep", 1, bi_time_sleep},
};
static ModuleEntry math_entries[] = {
    {"sqrt", 1, bi_math_sqrt},
    {"pow", 2, bi_math_pow},
    {"sin", 1, bi_math_sin},
    {"cos", 1, bi_math_cos},
    {"tan", 1, bi_math_tan},
    {"floor", 1, bi_math_floor},
    {"ceil", 1, bi_math_ceil},
    {"round", 1, bi_math_round},
    {"abs", 1, bi_math_abs},
    {"random", 0, bi_math_random},
    {"random_int", 2, bi_math_random_int},
};
static ModuleEntry os_entries[] = {
    {"getenv", 1, bi_os_getenv},
    {"exit", 1, bi_os_exit},
};
static ModuleEntry process_entries[] = {
    {"pid", 0, bi_process_pid},
    {"kill", -1, bi_process_kill},
    {"list", 0, bi_process_list},
    {"info", 1, bi_process_info},
};
static ModuleEntry net_entries[] = {
    {"scan_port", -1, bi_net_scan_port},
    {"scan_range", -1, bi_net_scan_range},
};
static ModuleEntry http_entries[] = {
    {"get", 1, bi_http_get},
};
static ModuleEntry bytes_entries[] = {
    {"new", 0, bi_bytes_new},
    {"from_str", 1, bi_bytes_from_str},
    {"from_hex", 1, bi_bytes_from_hex},
    {"from_int", -1, bi_bytes_from_int},
    {"to_int", 1, bi_bytes_to_int},
};
static ModuleEntry thread_entries[] = {
    {"spawn", -1, bi_thread_spawn},
    {"join", 1, bi_thread_join},
};

#define ARR_LEN(a) ((int)(sizeof(a)/sizeof((a)[0])))

static void register_builtins(Env *env) {
    env_define(env, "fs",      v_module("fs",      fs_entries,      ARR_LEN(fs_entries)));
    env_define(env, "time",    v_module("time",    time_entries,    ARR_LEN(time_entries)));
    env_define(env, "math",    v_module("math",    math_entries,    ARR_LEN(math_entries)));
    env_define(env, "os",      v_module("os",      os_entries,      ARR_LEN(os_entries)));
    env_define(env, "process", v_module("process", process_entries, ARR_LEN(process_entries)));
    env_define(env, "net",     v_module("net",     net_entries,     ARR_LEN(net_entries)));
    env_define(env, "http",    v_module("http",    http_entries,    ARR_LEN(http_entries)));
    env_define(env, "bytes",   v_module("bytes",   bytes_entries,   ARR_LEN(bytes_entries)));
    env_define(env, "thread",  v_module("thread",  thread_entries,  ARR_LEN(thread_entries)));

    static const struct { const char *name; int arity; Value (*fn)(Env*, Value*, int); } tab[] = {
        {"print", -1, bi_print}, {"eprintln", -1, bi_eprintln},
        {"len", 1, bi_len}, {"str", 1, bi_str}, {"int", 1, bi_int},
        {"push", 2, bi_push}, {"read_file", 1, bi_read_file},
        {"write_file", 2, bi_write_file}, {"run", 1, bi_run},
        {"open", 2, bi_open}, {"gc", 0, bi_gc},
        {"json_parse", 1, bi_json_parse},
        {"json_stringify", 1, bi_json_stringify},
        {"input", -1, bi_input},
        {"ord", 1, bi_ord},
        {"chr", 1, bi_chr},
    };
    for (size_t i = 0; i < sizeof(tab)/sizeof(tab[0]); i++) {
        Native *nv = malloc(sizeof(Native));
        if (!nv) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
        nv->name = tab[i].name; nv->arity = tab[i].arity; nv->fn = tab[i].fn;
        Value v = {0}; v.kind = V_NATIVE; v.native = nv;
        env_define(env, tab[i].name, v);
    }
}

/* ---------- Run ---------- */
int lolli_run_source(const char *src, const char *name) {
    (void)name; vm.max_objects = 1024;
    Arena *a = arena_new();
    LexResult lr = lolli_lex(a, src);
    Node *prog = lolli_parse(a, lr.toks, lr.ntok);
    vm.global_env = env_new(NULL); vm.current_env = vm.global_env;
    register_builtins(vm.global_env);
    Value ret = v_null();
    exec_block(vm.global_env, prog, &ret);
    
    vm.global_env = NULL;
    vm.current_env = NULL;
    gc_collect(); 
    return 0;
}

int lolli_run_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "lolli: cannot open %s\n", path); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    char *buf = malloc(sz + 1);
    if (!buf) { fprintf(stderr, "lolli: OOM\n"); return 1; }
    if (fread(buf, 1, sz, f) != (size_t)sz) {}
    buf[sz] = 0; fclose(f);
    int r = lolli_run_source(buf, path); free(buf); return r;
}