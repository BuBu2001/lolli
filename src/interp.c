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
#include <setjmp.h>
#include <dlfcn.h>
#include <locale.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/extensions/Xrender.h>
#include <X11/keysym.h>
#include <X11/Xft/Xft.h>
#include <png.h>


VM vm = {0};
static _Thread_local int g_call_depth = 0;

/* ---------- Per-thread state ---------- */
static _Thread_local Obj *t_current_chunk = NULL;
Obj *t_current_chunk_get(void) { return t_current_chunk; }
void t_current_chunk_set(Obj *c) { t_current_chunk = c; }

/* ---------- Обработка ошибок ---------- */
typedef struct TryCatch {
    jmp_buf env;
    struct TryCatch *prev;
} TryCatch;

static _Thread_local TryCatch *current_try = NULL;
static _Thread_local Value current_error = {0};

void lolli_throw(Value err) {
    t_current_chunk = NULL;
    g_call_depth = 0;
    if (!current_try) {
        fprintf(stderr, "lolli: unhandled error: ");
        v_print(stderr, err);
        fprintf(stderr, "\n");
        exit(1);
    }
    current_error = err;
    longjmp(current_try->env, 1);
}

void lolli_throw_str(const char *msg) {
    lolli_throw(v_str(msg));
}

/* ---------- GIL ---------- */
static pthread_mutex_t g_gil;
static pthread_once_t g_gil_once = PTHREAD_ONCE_INIT;
static int g_active_threads = 0;
static void init_gil(void) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_gil, &attr);
    pthread_mutexattr_destroy(&attr);
}

void gil_lock(void)   { pthread_mutex_lock(&g_gil); }
void gil_unlock(void) { pthread_mutex_unlock(&g_gil); }

/* ---------- GC roots ---------- */
#define GC_ROOT_MAX 16384
static _Thread_local Value gc_roots[GC_ROOT_MAX];
static _Thread_local int gc_root_count = 0;

void push_root(Value v) {
    if (gc_root_count < GC_ROOT_MAX) gc_roots[gc_root_count++] = v;
    else { fprintf(stderr, "lolli: GC roots overflow!\n"); exit(1); }
}
void pop_root(void) { if (gc_root_count > 0) gc_root_count--; }

static _Thread_local Env *t_current_env = NULL;

/* ---------- Forward declarations ---------- */
Value bi_push(Env *e, Value *a, int n);
Value call_value(Value f, Value *args, int nargs);
static Value eval(Env *env, Node *n);
typedef enum { SIG_NORMAL, SIG_RETURN, SIG_BREAK, SIG_CONTINUE } Signal;
static Signal exec_stmt(Env *env, Node *n, Value *retval);
static Signal exec_block(Env *env, Node *block, Value *retval);

typedef struct { const char *p; } JParser;
static Value jparse_value(JParser *j);
static void json_stringify_val(Value v, FILE *f);

/* ---------- GC allocator & collector ---------- */
void *gc_alloc(size_t size, ObjType type) {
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
        case OBJ_WINDOW: break;
        case OBJ_STRUCT: break;
        case OBJ_CHUNK: {
            ObjChunk *oc = (ObjChunk*)obj;
            for (int i = 0; i < oc->nconst; i++) mark_value(oc->constants[i]);
            break;
        }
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
            if (f->code) mark_object((Obj*)f->code);
            break;
        }
        case OBJ_FILE: break;
        case OBJ_THREAD: {
            ObjThread *t = (ObjThread*)obj;
            mark_value(t->fn);
            mark_value(t->result);
            if (t->args) for (int i = 0; i < t->nargs; i++) mark_value(t->args[i]);
            break;
        }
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
        case V_THREAD: mark_object((Obj*)v.thread); break;
        case V_WINDOW: mark_object((Obj*)v.window); break;
        case V_STRUCT: mark_object((Obj*)v.strct); break;
        case V_PTR: break;
        default: break;
    }
}

void gc_collect(void) {
    if (g_active_threads > 0) return;
    if (g_call_depth > 0) return;
    if (!vm.global_env) return;
    mark_object((Obj*)vm.global_env);
    mark_object((Obj*)t_current_env);
    mark_object(t_current_chunk);
    if (vm.globals) {
        for (int i = 0; i < vm.nglobals; i++) mark_value(vm.globals[i]);
    }
    for (int i = 0; i < gc_root_count; i++) mark_value(gc_roots[i]);

    Obj **obj = &vm.objects;
        for (Obj *o = vm.objects; o; o = o->next) {
        if (o->type == OBJ_CHUNK) mark_object(o);
    }
    while (*obj) {
        if (!(*obj)->marked) {
            Obj *unreached = *obj;
            *obj = unreached->next;
            switch (unreached->type) {
                case OBJ_STRING: free(((ObjString*)unreached)->chars); break;
                case OBJ_LIST: free(((ObjList*)unreached)->items); break;
                case OBJ_MAP: free(((ObjMap*)unreached)->entries); break;
                case OBJ_FN: break;
                case OBJ_MODULE: break;
                case OBJ_BYTES: free(((ObjBytes*)unreached)->data); break;
                case OBJ_CHUNK: {
                    ObjChunk *oc = (ObjChunk*)unreached;
                    free(oc->code);
                    free(oc->constants);
                    free(oc->lines);
                    for (int i = 0; i < oc->nnames; i++) free((void*)oc->names[i]);
                    free(oc->names);
                    break;
                }
                case OBJ_WINDOW: {
                    ObjWindow *w = (ObjWindow*)unreached;
                    if (!w->closed) {
                        Display *dpy = (Display*)w->dpy;
                        if (dpy) {
                            int scr = DefaultScreen(dpy);
                            if (w->xft_colors) {
                                XftColor *cc = (XftColor*)w->xft_colors;
                                for (int i = 0; i < w->ncolors; i++) {
                                    XftColorFree(dpy, DefaultVisual(dpy, scr),
                                                 DefaultColormap(dpy, scr), &cc[i]);
                                }
                                free(w->xft_colors);
                            }
                            if (w->xft_draw) XftDrawDestroy((XftDraw*)w->xft_draw);
                            if (w->xft_font) XftFontClose(dpy, (XftFont*)w->xft_font);
                            XFreeGC(dpy, (GC)w->gc);
                            XFreePixmap(dpy, (Pixmap)w->backbuf);
                            if (w->fontset) XFreeFontSet(dpy, (XFontSet)w->fontset);
                            XDestroyWindow(dpy, (Window)w->win);
                            XCloseDisplay(dpy);
                        }
                    }
                    break;
                }
                case OBJ_THREAD: {
                    ObjThread *t = (ObjThread*)unreached;
                    if (t->args) free(t->args);
                    break;
                }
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
                case OBJ_STRUCT: {
                    ObjStruct *s = (ObjStruct*)unreached;
                    for (int i = 0; i < s->nfields; i++) free(s->names[i]);
                    free(s->names);
                    free(s->codes);
                    free(s->offsets);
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
        case V_THREAD: return "thread";
        case V_WINDOW: return "window";
        case V_PTR: return "ptr";
        case V_STRUCT: return "struct";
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
        case V_THREAD: return true;
        case V_WINDOW: return !v.window->closed;
        case V_PTR: return v.ptr != 0;
        case V_STRUCT: return true;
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
        case V_PTR: return (long long)v.ptr;
        case V_BYTES:
            if (v.bytes->len == 1) return v.bytes->data[0];
            lolli_throw_str("cannot convert multi-byte Bytes to int");
            return 0;
        default:
            lolli_throw_str("cannot convert to int");
            return 0;
    }
}

double v_to_double(Value v) {
    switch (v.kind) {
        case V_INT: return (double)v.i;
        case V_FLOAT: return v.f;
        case V_BOOL: return v.b ? 1.0 : 0.0;
        case V_STR: return atof(v.str->chars);
        case V_NULL: return 0.0;
        case V_PTR: return (double)v.ptr;
        case V_BYTES:
            if (v.bytes->len == 1) return (double)v.bytes->data[0];
            lolli_throw_str("cannot convert multi-byte Bytes to float");
            return 0.0;
        default:
            lolli_throw_str("cannot convert to float");
            return 0.0;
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
        case V_WINDOW: return a.window == b.window;
        case V_PTR: return a.ptr == b.ptr;
        case V_STRUCT: return a.strct == b.strct;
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
        case V_THREAD: fprintf(f, "<thread %p>", (void*)v.thread); break;
        case V_WINDOW: fprintf(f, "<window %s>", v.window->closed ? "closed" : "open"); break;
        case V_PTR: fprintf(f, "ptr(0x%llx)", (unsigned long long)v.ptr); break;
        case V_STRUCT:
            fprintf(f, "<struct %d fields, %zu bytes>", v.strct->nfields, v.strct->size);
            break;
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
    for (int i = 0; i < e->len; i++) {
        if (!strcmp(e->names[i], name)) { e->vals[i] = v; return; }
    }
    if (e->len == e->cap) {
        e->cap = e->cap ? e->cap * 2 : 16;
        const char **new_names = realloc((void*)e->names, e->cap * sizeof(const char*));
        Value *new_vals = realloc(e->vals, e->cap * sizeof(Value));
        if (!new_names || !new_vals) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
        e->names = new_names;
        e->vals = new_vals;
    }
    e->names[e->len] = name;
    e->vals[e->len] = v;
    e->len++;
}
void env_assign(Env *e, const char *name, Value v) {
    Value *slot = env_find(e, name);
    if (!slot) lolli_throw_str("assignment to undefined variable");
    *slot = v;
}

/* ---------- Map utils ---------- */
static void map_set(ObjMap *m, Value key, Value val) {
    for (int i = 0; i < m->len; i++)
        if (v_eq(m->entries[i].key, key)) { m->entries[i].val = val; return; }
    if (m->len == m->cap) {
        m->cap *= 2;
        MapEntry *ne = realloc(m->entries, m->cap * sizeof(MapEntry));
        if (!ne) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
        m->entries = ne;
    }
    m->entries[m->len].key = key;
    m->entries[m->len].val = val;
    m->len++;
}
void map_set_export(ObjMap *m, Value key, Value val) { map_set(m, key, val); }
Value map_get_export(Value m, Value key) {
    if (m.kind != V_MAP) lolli_throw_str("not a map");
    for (int i = 0; i < m.map->len; i++)
        if (v_eq(m.map->entries[i].key, key)) return m.map->entries[i].val;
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

/* ---------- bi_push ---------- */
Value bi_push(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2 || a[0].kind != V_LIST) lolli_throw_str("push(list, x)");
    ObjList *l = a[0].list;
    if (l->len == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        Value *ni = realloc(l->items, (size_t)l->cap * sizeof(Value));
        if (!ni) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
        l->items = ni;
    }
    l->items[l->len++] = a[1];
    return v_null();
}

/* ---------- JSON ---------- */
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
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("json_parse(str)");
    JParser j = { a[0].str->chars };
    return jparse_value(&j);
}
static Value bi_json_stringify(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) lolli_throw_str("json_stringify(val)");
    char *buf = NULL; size_t sz = 0;
    FILE *f = open_memstream(&buf, &sz);
    json_stringify_val(a[0], f);
    fclose(f);
    Value res = v_str(buf);
    free(buf);
    return res;
}

/* ---------- fs.* ---------- */
static Value bi_fs_exists(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("fs.exists(path)");
    return v_bool(access(a[0].str->chars, F_OK) == 0);
}
static Value bi_fs_listdir(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("fs.listdir(path)");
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
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("fs.stat(path)");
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
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("fs.remove(path)");
    return v_bool(unlink(a[0].str->chars) == 0);
}
static Value bi_fs_mkdir(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("fs.mkdir(path)");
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
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("fs.chdir(path)");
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
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) fs_walk_rec(full, list);
    }
    closedir(d);
}
static Value bi_fs_walk(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("fs.walk(path)");
    Value list = v_list(); push_root(list);
    fs_walk_rec(a[0].str->chars, &list);
    pop_root(); return list;
}

/* ---------- time.* ---------- */
static Value bi_time_now(Env *e, Value *a, int n) {
    (void)e; (void)a; (void)n;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return v_int((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}
static Value bi_time_sleep(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) lolli_throw_str("time.sleep(ms)");
    long long ms = v_to_int(a[0]);
    if (ms > 0) {
        pthread_mutex_unlock(&g_gil);
        struct timespec ts;
        ts.tv_sec = ms / 1000;
        ts.tv_nsec = (ms % 1000) * 1000000L;
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&g_gil);
    }
    return v_null();
}

/* ---------- math.* ---------- */
static Value bi_math_sqrt(Env *e, Value *a, int n) { (void)e; if (n != 1) lolli_throw_str("sqrt"); return v_float(sqrt(v_to_double(a[0]))); }
static Value bi_math_pow(Env *e, Value *a, int n) { (void)e; if (n != 2) lolli_throw_str("pow"); return v_float(pow(v_to_double(a[0]), v_to_double(a[1]))); }
static Value bi_math_sin(Env *e, Value *a, int n) { (void)e; if (n != 1) lolli_throw_str("sin"); return v_float(sin(v_to_double(a[0]))); }
static Value bi_math_cos(Env *e, Value *a, int n) { (void)e; if (n != 1) lolli_throw_str("cos"); return v_float(cos(v_to_double(a[0]))); }
static Value bi_math_tan(Env *e, Value *a, int n) { (void)e; if (n != 1) lolli_throw_str("tan"); return v_float(tan(v_to_double(a[0]))); }
static Value bi_math_floor(Env *e, Value *a, int n) { (void)e; if (n != 1) lolli_throw_str("floor"); return v_float(floor(v_to_double(a[0]))); }
static Value bi_math_ceil(Env *e, Value *a, int n) { (void)e; if (n != 1) lolli_throw_str("ceil"); return v_float(ceil(v_to_double(a[0]))); }
static Value bi_math_round(Env *e, Value *a, int n) { (void)e; if (n != 1) lolli_throw_str("round"); return v_float(round(v_to_double(a[0]))); }
static Value bi_math_abs(Env *e, Value *a, int n) {
    (void)e; if (n != 1) lolli_throw_str("abs");
    if (a[0].kind == V_INT) return v_int(a[0].i < 0 ? -a[0].i : a[0].i);
    return v_float(fabs(v_to_double(a[0])));
}
static Value bi_math_random(Env *e, Value *a, int n) { (void)e; (void)a; (void)n; return v_float((double)rand() / RAND_MAX); }
static Value bi_math_random_int(Env *e, Value *a, int n) {
    (void)e; if (n != 2) lolli_throw_str("random_int");
    long long lo = v_to_int(a[0]), hi = v_to_int(a[1]);
    if (hi < lo) { long long t = lo; lo = hi; hi = t; }
    return v_int(lo + rand() % (hi - lo + 1));
}

/* ---------- os.* ---------- */
static Value bi_os_getenv(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("os.getenv(name)");
    const char *v = getenv(a[0].str->chars);
    return v ? v_str(v) : v_null();
}
static Value bi_os_exit(Env *e, Value *a, int n) {
    (void)e;
    exit((n >= 1) ? (int)v_to_int(a[0]) : 0);
    return v_null();
}
static Value bi_os_exec(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("os.exec(cmd)");
    const char *cmd = a[0].str->chars;
    FILE *fp = popen(cmd, "r");
    if (!fp) return v_list();
    Value lst = v_list(); push_root(lst);
    char buf[4096];
    while (fgets(buf, sizeof buf, fp)) {
        size_t len = strlen(buf);
        while (len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r')) buf[--len] = 0;
        Value s = v_str(buf); push_root(s);
        bi_push(NULL, (Value[]){lst, s}, 2);
        pop_root();
    }
    pclose(fp);
    pop_root();
    return lst;
}
/* ---------- process.* ---------- */
static Value bi_process_pid(Env *e, Value *a, int n) {
    (void)e; (void)a; (void)n;
    return v_int((long long)getpid());
}
static Value bi_process_kill(Env *e, Value *a, int n) {
    (void)e;
    if (n < 1) lolli_throw_str("process.kill(pid, [signal])");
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
    if (n != 1) lolli_throw_str("process.info(pid)");
    int pid = (int)v_to_int(a[0]);
    ProcStat ps;
    if (!read_proc_stat(pid, &ps)) return v_null();
    unsigned long long total = read_total_cpu_jiffies();
    return proc_to_map(&ps, total);
}

/* ---------- net.* ---------- */
static Value bi_net_scan_port(Env *e, Value *a, int n) {
    (void)e;
    if (n < 2 || n > 3) lolli_throw_str("net.scan_port(host, port, [timeout])");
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

    pthread_mutex_unlock(&g_gil);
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
    pthread_mutex_lock(&g_gil);

    close(sock);
    freeaddrinfo(res);
    return v_bool(opened);
}
static Value bi_net_scan_range(Env *e, Value *a, int n) {
    (void)e;
    if (n < 3 || n > 4) lolli_throw_str("net.scan_range(host, start, end, [timeout])");
    int start = (int)v_to_int(a[1]);
    int end = (int)v_to_int(a[2]);
    int timeout_ms = (n == 4) ? (int)v_to_int(a[3]) : 200;
    Value lst = v_list(); push_root(lst);
    for (int p = start; p <= end; p++) {
        Value args[3] = { a[0], v_int(p), v_int(timeout_ms) };
        Value res = bi_net_scan_port(NULL, args, 3);
        if (res.b) bi_push(NULL, (Value[]){lst, v_int(p)}, 2);
    }
    pop_root(); return lst;
}

/* ---------- http.* ---------- */
static Value bi_http_get(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("http.get(url)");
    const char *url = a[0].str->chars;
    if (strncmp(url, "http://", 7) != 0) lolli_throw_str("only http:// supported");
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    char host[256], path[1024];
    int port = 80;
    if (!slash) { strncpy(host, p, sizeof host - 1); host[sizeof host - 1] = 0; strcpy(path, "/"); }
    else {
        size_t hlen = slash - p;
        if (hlen >= sizeof host) hlen = sizeof host - 1;
        memcpy(host, p, hlen); host[hlen] = 0;
        strncpy(path, slash, sizeof path - 1); path[sizeof path - 1] = 0;
    }
    char *colon = strchr(host, ':');
    if (colon) { *colon = 0; port = atoi(colon + 1); }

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
        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: LoLLI/1.2\r\nConnection: close\r\n\r\n",
        path, host);

    pthread_mutex_unlock(&g_gil);
    send(sock, request, strlen(request), 0);
    char *response = NULL; size_t cap = 0, len = 0;
    char tmp[4096]; ssize_t got;
    while ((got = recv(sock, tmp, sizeof tmp, 0)) > 0) {
        if (len + got + 1 > cap) {
            cap = (len + got + 1) * 2;
            char *nb = realloc(response, cap);
            if (!nb) { free(response); close(sock); pthread_mutex_lock(&g_gil); return v_null(); }
            response = nb;
        }
        memcpy(response + len, tmp, got);
        len += got;
    }
    pthread_mutex_lock(&g_gil);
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

/* ---------- input / ord / chr / print / type ---------- */
static Value bi_input(Env *e, Value *a, int n) {
    (void)e;
    if (n >= 1 && a[0].kind == V_STR) { fputs(a[0].str->chars, stdout); fflush(stdout); }
    pthread_mutex_unlock(&g_gil);
    char buf[4096];
    if (!fgets(buf, sizeof buf, stdin)) { pthread_mutex_lock(&g_gil); return v_null(); }
    pthread_mutex_lock(&g_gil);
    size_t len = strlen(buf);
    while (len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r')) buf[--len] = 0;
    return v_str(buf);
}
static Value bi_ord(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR || a[0].str->len < 1)
        lolli_throw_str("ord(str) needs non-empty string");
    return v_int((unsigned char)a[0].str->chars[0]);
}
static Value bi_chr(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) lolli_throw_str("chr(int)");
    char buf[1] = { (char)v_to_int(a[0]) };
    return v_strn(buf, 1);
}
static Value bi_print(Env *e, Value *a, int n) {
    (void)e;
    for (int i = 0; i < n; i++) {
        if (i) fputc(' ', stdout);
        v_print(stdout, a[i]);
    }
    fputc('\n', stdout);
    fflush(stdout);
    return v_null();
}
static Value bi_type(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) lolli_throw_str("type(x)");
    return v_str(v_typename(a[0]));
}

/* ---------- open / str / write_file / gc ---------- */
static Value bi_open(Env *e, Value *a, int n) {
    (void)e;
    if (n < 1 || n > 2 || a[0].kind != V_STR) lolli_throw_str("open(path, [mode])");
    const char *path = a[0].str->chars;
    const char *mode = (n == 2 && a[1].kind == V_STR) ? a[1].str->chars : "r";
    FILE *fp = fopen(path, mode);
    if (!fp) {
        char buf[512];
        snprintf(buf, sizeof buf, "open: cannot open '%s' mode '%s'", path, mode);
        lolli_throw_str(buf);
    }
    return v_file(fp);
}
static Value bi_str(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) lolli_throw_str("str(x)");
    char *s = v_to_string(a[0]);
    Value v = v_str(s);
    free(s);
    return v;
}
static Value bi_write_file(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2 || a[0].kind != V_STR) lolli_throw_str("write_file(path, data)");
    const char *path = a[0].str->chars;
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        char buf[512];
        snprintf(buf, sizeof buf, "write_file: cannot open '%s'", path);
        lolli_throw_str(buf);
    }
    if (a[1].kind == V_STR) fwrite(a[1].str->chars, 1, a[1].str->len, fp);
    else if (a[1].kind == V_BYTES) fwrite(a[1].bytes->data, 1, a[1].bytes->len, fp);
    else {
        char *s = v_to_string(a[1]);
        fwrite(s, 1, strlen(s), fp);
        free(s);
    }
    fclose(fp);
    return v_null();
}
static Value bi_gc(Env *e, Value *a, int n) {
    (void)e; (void)a; (void)n;
    gc_collect();
    return v_null();
}

/* ---------- bytes.* ---------- */
static Value bi_bytes_new(Env *e, Value *a, int n) { (void)e; (void)a; (void)n; return v_bytes_empty(); }
static Value bi_bytes_from_str(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("bytes.from_str(str)");
    return v_bytes((unsigned char*)a[0].str->chars, a[0].str->len);
}
static Value bi_bytes_from_hex(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("bytes.from_hex(str)");
    const char *s = a[0].str->chars;
    int sl = a[0].str->len;
    if (sl % 2 != 0) lolli_throw_str("hex string must have even length");
    int out_len = sl / 2;
    unsigned char *out = malloc(out_len > 0 ? out_len : 1);
    if (!out) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
    for (int i = 0; i < out_len; i++) {
        int hi = hexval(s[i*2]);
        int lo = hexval(s[i*2+1]);
        if (hi < 0 || lo < 0) { free(out); lolli_throw_str("invalid hex char"); }
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    Value v = v_bytes(out, out_len);
    free(out);
    return v;
}
static Value bi_bytes_from_int(Env *e, Value *a, int n) {
    (void)e;
    if (n < 1 || n > 2) lolli_throw_str("bytes.from_int(n, [size])");
    long long val = v_to_int(a[0]);
    int size = (n == 2) ? (int)v_to_int(a[1]) : 4;
    if (size < 1 || size > 8) lolli_throw_str("size must be 1..8");
    unsigned char buf[8];
    for (int i = 0; i < size; i++) buf[i] = (unsigned char)((val >> (i*8)) & 0xFF);
    return v_bytes(buf, size);
}
static Value bi_bytes_to_int(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_BYTES) lolli_throw_str("bytes.to_int(bytes)");
    if (a[0].bytes->len > 8) lolli_throw_str("bytes too long for int");
    long long val = 0;
    for (int i = 0; i < a[0].bytes->len; i++)
        val |= ((long long)a[0].bytes->data[i]) << (i*8);
    return v_int(val);
}

/* ---------- ui.* (X11 + Xft) ---------- */
typedef struct XftColorCacheEntry {
    unsigned long rgb;
    XftColor color;
} XftColorCacheEntry;

static XftColor *xft_get_color(ObjWindow *ow, unsigned long rgb) {
    XftColorCacheEntry *cache = (XftColorCacheEntry*)ow->xft_colors;
    for (int i = 0; i < ow->ncolors; i++)
        if (cache[i].rgb == rgb) return &cache[i].color;
    if (ow->ncolors == ow->capcolors) {
        int nc = ow->capcolors ? ow->capcolors * 2 : 16;
        XftColorCacheEntry *ne = realloc(ow->xft_colors, nc * sizeof(*ne));
        if (!ne) return NULL;
        ow->xft_colors = ne;
        ow->capcolors = nc;
        cache = (XftColorCacheEntry*)ow->xft_colors;
    }
    Display *dpy = (Display*)ow->dpy;
    int scr = DefaultScreen(dpy);
    XRenderColor xrc;
    xrc.red   = (unsigned short)(((rgb >> 16) & 0xFF) * 0x0101);
    xrc.green = (unsigned short)(((rgb >>  8) & 0xFF) * 0x0101);
    xrc.blue  = (unsigned short)(( rgb        & 0xFF) * 0x0101);
    xrc.alpha = 0xFFFF;
    if (!XftColorAllocValue(dpy, DefaultVisual(dpy, scr),
                            DefaultColormap(dpy, scr), &xrc, &cache[ow->ncolors].color))
        return NULL;
    cache[ow->ncolors].rgb = rgb;
    ow->ncolors++;
    return &cache[ow->ncolors - 1].color;
}

static Value bi_ui_create_window(Env *e, Value *a, int n) {
    (void)e;
    if (n != 3) lolli_throw_str("ui.create_window(width, height, title)");
    int width = (int)v_to_int(a[0]);
    int height = (int)v_to_int(a[1]);
    const char *title = a[2].str->chars;

    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) lolli_throw_str("cannot open X11 display");
    int screen = DefaultScreen(dpy);
    Window win = XCreateSimpleWindow(dpy, RootWindow(dpy, screen), 10, 10, width, height, 1,
                                     BlackPixel(dpy, screen), WhitePixel(dpy, screen));
    XSelectInput(dpy, win,
             ExposureMask | KeyPressMask |
             ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
             StructureNotifyMask);
    XStoreName(dpy, win, title);
    XClassHint class_hint;
    class_hint.res_name = (char*)"lolli-code";
    class_hint.res_class = (char*)"Lolli-Code";
    XSetClassHint(dpy, win, &class_hint);
    XMapWindow(dpy, win);
    GC gc = XCreateGC(dpy, win, 0, NULL);

    XFontSet fontset = NULL;
    {
        char **missing = NULL;
        int nmissing = 0;
        char *def = NULL;
        fontset = XCreateFontSet(dpy, "-*-*-*-*-*-*-*-*-*-*-*-*-*,*",
                                  &missing, &nmissing, &def);
        if (nmissing > 0 && missing) XFreeStringList(missing);
        if (!fontset) {
            XFontStruct *font = XLoadQueryFont(dpy, "fixed");
            if (font) XSetFont(dpy, gc, font->fid);
        }
    }

    int depth = DefaultDepth(dpy, screen);
    Pixmap backbuf = XCreatePixmap(dpy, win, width, height, depth);
    XSetForeground(dpy, gc, BlackPixel(dpy, screen));
    XFillRectangle(dpy, backbuf, gc, 0, 0, width, height);

    Atom wmDelete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, win, &wmDelete, 1);

    XftFont *xft_font = NULL;
    XftDraw *xft_draw = NULL;
    Visual *vis = DefaultVisual(dpy, screen);
    Colormap cmap = DefaultColormap(dpy, screen);
    xft_font = XftFontOpenName(dpy, screen, "monospace:size=10");
    if (!xft_font) xft_font = XftFontOpenName(dpy, screen, "sans:size=10");
    if (xft_font) {
        xft_draw = XftDrawCreate(dpy, (Drawable)backbuf, vis, cmap);
        if (!xft_draw) { XftFontClose(dpy, xft_font); xft_font = NULL; }
    }

    ObjWindow *ow = gc_alloc(sizeof(ObjWindow), OBJ_WINDOW);
    ow->dpy = dpy; ow->win = win; ow->backbuf = backbuf;
    ow->gc = gc; ow->fontset = fontset;
    ow->xft_draw = xft_draw; ow->xft_font = xft_font;
    ow->xft_colors = NULL; ow->ncolors = 0; ow->capcolors = 0;
    ow->wmDelete = wmDelete;
    ow->width = width; ow->height = height; ow->closed = false;

    Value v = {0}; v.kind = V_WINDOW; v.window = ow;
    return v;
}

static Value bi_ui_poll_event(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_WINDOW) lolli_throw_str("ui.poll_event(win)");
    ObjWindow *ow = a[0].window;
    if (ow->closed) return v_null();
    Display *dpy = (Display*)ow->dpy;

    while (XPending(dpy)) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        if (ev.type == ClientMessage) {
            if ((Atom)ev.xclient.data.l[0] == (Atom)ow->wmDelete) {
                ow->closed = true;
                return v_str("close");
            }
        } else if (ev.type == KeyPress) {
            return v_str("keypress");
        } else if (ev.type == ButtonPress) {
            Value m = v_map(); push_root(m);
            map_set(m.map, v_str("type"), v_str("click"));
            map_set(m.map, v_str("x"), v_int(ev.xbutton.x));
            map_set(m.map, v_str("y"), v_int(ev.xbutton.y));
            map_set(m.map, v_str("button"), v_int(ev.xbutton.button));
            pop_root();
            return m;
        } else if (ev.type == Expose) {
            return v_str("expose");
        } else if (ev.type == ConfigureNotify) {
            ow->width = ev.xconfigure.width;
            ow->height = ev.xconfigure.height;
        }
    }
    return v_null();
}

static Value bi_ui_clear(Env *e, Value *a, int n) {
    (void)e;
    if (n != 4) lolli_throw_str("ui.clear(win, r, g, b)");
    ObjWindow *ow = a[0].window;
    int r = (int)v_to_int(a[1]);
    int g = (int)v_to_int(a[2]);
    int b = (int)v_to_int(a[3]);
    Display *dpy = (Display*)ow->dpy;
    XSetForeground(dpy, (GC)ow->gc, (r << 16) | (g << 8) | b);
    XFillRectangle(dpy, (Pixmap)ow->backbuf, (GC)ow->gc, 0, 0, ow->width, ow->height);
    return v_null();
}

static Value bi_ui_draw_rect(Env *e, Value *a, int n) {
    (void)e;
    if (n != 8) lolli_throw_str("ui.draw_rect(win, x, y, w, h, r, g, b)");
    ObjWindow *ow = a[0].window;
    int x = (int)v_to_int(a[1]);
    int y = (int)v_to_int(a[2]);
    int w = (int)v_to_int(a[3]);
    int h = (int)v_to_int(a[4]);
    int r = (int)v_to_int(a[5]);
    int g = (int)v_to_int(a[6]);
    int b = (int)v_to_int(a[7]);
    Display *dpy = (Display*)ow->dpy;
    XSetForeground(dpy, (GC)ow->gc, (r << 16) | (g << 8) | b);
    XFillRectangle(dpy, (Pixmap)ow->backbuf, (GC)ow->gc, x, y, w, h);
    return v_null();
}

static Value bi_ui_draw_text(Env *e, Value *a, int n) {
    (void)e;
    if (n != 7) lolli_throw_str("ui.draw_text(win, x, y, text, r, g, b)");
    ObjWindow *ow = a[0].window;
    int x = (int)v_to_int(a[1]);
    int y = (int)v_to_int(a[2]);
    const char *text = a[3].str->chars;
    int r = (int)v_to_int(a[4]);
    int g = (int)v_to_int(a[5]);
    int b = (int)v_to_int(a[6]);
    Display *dpy = (Display*)ow->dpy;
    unsigned long rgb = ((unsigned long)(r & 0xFF) << 16)
                      | ((unsigned long)(g & 0xFF) << 8)
                      |  (unsigned long)(b & 0xFF);
    if (ow->xft_draw && ow->xft_font) {
        XftColor *xc = xft_get_color(ow, rgb);
        if (xc) {
            XftDrawStringUtf8((XftDraw*)ow->xft_draw, xc, (XftFont*)ow->xft_font,
                              x, y, (const FcChar8*)text, (int)strlen(text));
            return v_null();
        }
    }
    XSetForeground(dpy, (GC)ow->gc, rgb);
    if (ow->fontset) {
        Xutf8DrawString(dpy, (Pixmap)ow->backbuf, (XFontSet)ow->fontset,
                        (GC)ow->gc, x, y, text, (int)strlen(text));
    } else {
        XDrawString(dpy, (Pixmap)ow->backbuf, (GC)ow->gc, x, y, text, (int)strlen(text));
    }
    return v_null();
}

/* ---------- UI: расширения для Lolli Code ---------- */

/* Линия (для курсора, разделителей) */
static Value bi_ui_draw_line(Env *e, Value *a, int n) {
    (void)e;
    if (n != 8) lolli_throw_str("ui.draw_line(win, x1, y1, x2, y2, r, g, b)");
    ObjWindow *ow = a[0].window;
    int x1 = (int)v_to_int(a[1]);
    int y1 = (int)v_to_int(a[2]);
    int x2 = (int)v_to_int(a[3]);
    int y2 = (int)v_to_int(a[4]);
    int r  = (int)v_to_int(a[5]);
    int g  = (int)v_to_int(a[6]);
    int b  = (int)v_to_int(a[7]);
    Display *dpy = (Display*)ow->dpy;
    XSetForeground(dpy, (GC)ow->gc, (r << 16) | (g << 8) | b);
    XDrawLine(dpy, (Pixmap)ow->backbuf, (GC)ow->gc, x1, y1, x2, y2);
    return v_null();
}

/* Рамка (только контур) */
static Value bi_ui_draw_rect_outline(Env *e, Value *a, int n) {
    (void)e;
    if (n != 8) lolli_throw_str("ui.draw_rect_outline(win, x, y, w, h, r, g, b)");
    ObjWindow *ow = a[0].window;
    int x = (int)v_to_int(a[1]);
    int y = (int)v_to_int(a[2]);
    int w = (int)v_to_int(a[3]);
    int h = (int)v_to_int(a[4]);
    int r = (int)v_to_int(a[5]);
    int g = (int)v_to_int(a[6]);
    int b = (int)v_to_int(a[7]);
    Display *dpy = (Display*)ow->dpy;
    XSetForeground(dpy, (GC)ow->gc, (r << 16) | (g << 8) | b);
    XDrawRectangle(dpy, (Pixmap)ow->backbuf, (GC)ow->gc, x, y, w - 1, h - 1);
    return v_null();
}

/* Ширина/высота текста в пикселях (для позиционирования курсора) */
static Value bi_ui_measure_text(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2 || a[0].kind != V_WINDOW || a[1].kind != V_STR)
        lolli_throw_str("ui.measure_text(win, text)");
    ObjWindow *ow = a[0].window;
    Display *dpy = (Display*)ow->dpy;
    const char *text = a[1].str->chars;
    int len = a[1].str->len;
    int w = 0, h = 0;
    if (ow->xft_font) {
        XGlyphInfo ext;
        XftTextExtentsUtf8(dpy, (XftFont*)ow->xft_font,
                           (const FcChar8*)text, len, &ext);
        w = ext.xOff;
        h = ext.height;
    } else if (ow->fontset) {
        XRectangle ink, log;
        Xutf8TextExtents((XFontSet)ow->fontset, text, len, &ink, &log);
        w = log.width;
        h = log.height;
    } else {
        /* fallback: ~8px на символ */
        w = len * 8;
        h = 14;
    }
    Value m = v_map(); push_root(m);
    map_set_export(m.map, v_str("w"), v_int(w));
    map_set_export(m.map, v_str("h"), v_int(h));
    pop_root();
    return m;
}

/* Смена заголовка окна (для "Lolli Code — filename *") */
static Value bi_ui_set_title(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2 || a[0].kind != V_WINDOW || a[1].kind != V_STR)
        lolli_throw_str("ui.set_title(win, title)");
    ObjWindow *ow = a[0].window;
    Display *dpy = (Display*)ow->dpy;
    XStoreName(dpy, (Window)ow->win, a[1].str->chars);
    XFlush(dpy);
    return v_null();
}

/* Полное событие — всегда map или null */
static Value bi_ui_poll_event_full(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_WINDOW) lolli_throw_str("ui.poll_event_full(win)");
    ObjWindow *ow = a[0].window;
    if (ow->closed) return v_null();
    Display *dpy = (Display*)ow->dpy;

    while (XPending(dpy)) {
        XEvent ev;
        XNextEvent(dpy, &ev);

        if (ev.type == ClientMessage) {
            if ((Atom)ev.xclient.data.l[0] == (Atom)ow->wmDelete) {
                ow->closed = true;
                Value m = v_map(); push_root(m);
                map_set_export(m.map, v_str("type"), v_str("close"));
                pop_root();
                return m;
            }
        } else if (ev.type == KeyPress) {
            char buf[32] = {0};
            KeySym ks = 0;
            XComposeStatus cs = {0};
            int len = XLookupString(&ev.xkey, buf, sizeof(buf) - 1, &ks, &cs);
            Value m = v_map(); push_root(m);
            map_set_export(m.map, v_str("type"), v_str("key"));
            map_set_export(m.map, v_str("sym"),  v_int((long long)ks));
            map_set_export(m.map, v_str("mod"),  v_int(ev.xkey.state));
            if (len > 0) {
                /* Фильтруем control-символы (Ctrl+A даёт '\x01') */
                int printable = 1;
                for (int i = 0; i < len; i++) {
                    unsigned char c = (unsigned char)buf[i];
                    if (c < 0x20 || c == 0x7f) { printable = 0; break; }
                }
                if (printable) {
                    map_set_export(m.map, v_str("char"), v_strn(buf, len));
                } else {
                    map_set_export(m.map, v_str("char"), v_str(""));
                }
            } else {
                map_set_export(m.map, v_str("char"), v_str(""));
            }
            pop_root();
            return m;
        } else if (ev.type == ButtonPress) {
            Value m = v_map(); push_root(m);
            map_set_export(m.map, v_str("type"),   v_str("click"));
            map_set_export(m.map, v_str("x"),      v_int(ev.xbutton.x));
            map_set_export(m.map, v_str("y"),      v_int(ev.xbutton.y));
            map_set_export(m.map, v_str("button"), v_int(ev.xbutton.button));
            map_set_export(m.map, v_str("mod"),    v_int(ev.xbutton.state));
            pop_root();
            return m;
        } else if (ev.type == ButtonRelease) {
            Value m = v_map(); push_root(m);
            map_set_export(m.map, v_str("type"),   v_str("release"));
            map_set_export(m.map, v_str("x"),      v_int(ev.xbutton.x));
            map_set_export(m.map, v_str("y"),      v_int(ev.xbutton.y));
            map_set_export(m.map, v_str("button"), v_int(ev.xbutton.button));
            pop_root();
            return m;
        } else if (ev.type == MotionNotify) {
            /* Только при зажатой кнопке — иначе это просто hover */
            if (ev.xmotion.state & (Button1Mask | Button3Mask)) {
                Value m = v_map(); push_root(m);
                map_set_export(m.map, v_str("type"), v_str("motion"));
                map_set_export(m.map, v_str("x"),    v_int(ev.xmotion.x));
                map_set_export(m.map, v_str("y"),    v_int(ev.xmotion.y));
                pop_root();
                return m;
            }
        } else if (ev.type == Expose) {
            Value m = v_map(); push_root(m);
            map_set_export(m.map, v_str("type"), v_str("expose"));
            pop_root();
            return m;
        } else if (ev.type == ConfigureNotify) {
            ow->width = ev.xconfigure.width;
            ow->height = ev.xconfigure.height;
            /* Расширяем backbuf под новый размер */
            int depth = DefaultDepth(dpy, DefaultScreen(dpy));
            Pixmap newbuf = XCreatePixmap(dpy, (Window)ow->win,
                                          ow->width, ow->height, depth);
            XSetForeground(dpy, (GC)ow->gc, BlackPixel(dpy, DefaultScreen(dpy)));
            XFillRectangle(dpy, newbuf, (GC)ow->gc, 0, 0, ow->width, ow->height);
            XFreePixmap(dpy, (Pixmap)ow->backbuf);
            ow->backbuf = newbuf;
            if (ow->xft_draw) {
                XftDrawDestroy((XftDraw*)ow->xft_draw);
                ow->xft_draw = XftDrawCreate(dpy, (Drawable)newbuf,
                                             DefaultVisual(dpy, DefaultScreen(dpy)),
                                             DefaultColormap(dpy, DefaultScreen(dpy)));
            }
            Value m = v_map(); push_root(m);
            map_set_export(m.map, v_str("type"), v_str("resize"));
            map_set_export(m.map, v_str("w"), v_int(ow->width));
            map_set_export(m.map, v_str("h"), v_int(ow->height));
            pop_root();
            return m;
        }
    }
    return v_null();
}

/* Метрики шрифта — для точного позиционирования курсора */
static Value bi_ui_font_metrics(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_WINDOW) lolli_throw_str("ui.font_metrics(win)");
    ObjWindow *ow = a[0].window;
    int ascent = 10, descent = 3, height = 13, max_adv = 8;
    if (ow->xft_font) {
        XftFont *f = (XftFont*)ow->xft_font;
        ascent  = f->ascent;
        descent = f->descent;
        height  = f->height;
        max_adv = f->max_advance_width;
    }
    Value m = v_map(); push_root(m);
    map_set_export(m.map, v_str("ascent"),  v_int(ascent));
    map_set_export(m.map, v_str("descent"), v_int(descent));
    map_set_export(m.map, v_str("height"),  v_int(height));
    map_set_export(m.map, v_str("max_advance"), v_int(max_adv));
    pop_root();
    return m;
}

/* Загрузить один PNG → [w, h, pixels...] в out_data. Возвращает 1 при успехе. */
static int read_png_to_icon(const char *path, unsigned long **out_data, unsigned long *out_size) {
    *out_data = NULL;
    *out_size = 0;

    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;

    unsigned char sig[8];
    if (fread(sig, 1, 8, fp) != 8 || png_sig_cmp(sig, 0, 8) != 0) {
        fclose(fp); return 0;
    }

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) { fclose(fp); return 0; }
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, NULL, NULL); fclose(fp); return 0; }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, NULL); fclose(fp); return 0;
    }

    png_init_io(png, fp);
    png_set_sig_bytes(png, 8);
    png_read_info(png, info);

    int w = png_get_image_width(png, info);
    int h = png_get_image_height(png, info);
    int color_type = png_get_color_type(png, info);
    int bit_depth  = png_get_bit_depth(png, info);

    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
        png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_PALETTE)
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);

    png_read_update_info(png, info);

    size_t row_bytes = png_get_rowbytes(png, info);
    unsigned char *pixels = malloc(row_bytes * h);
    png_bytep *rows = malloc(sizeof(png_bytep) * h);
    for (int y = 0; y < h; y++) rows[y] = pixels + y * row_bytes;
    png_read_image(png, rows);
    png_read_end(png, NULL);
    png_destroy_read_struct(&png, &info, NULL);
    fclose(fp);
    free(rows);

    unsigned long size = 2 + (unsigned long)w * h;
    unsigned long *data = malloc(size * sizeof(unsigned long));
    data[0] = (unsigned long)w;
    data[1] = (unsigned long)h;
    for (int i = 0; i < w * h; i++) {
        unsigned char R = pixels[i*4 + 0];
        unsigned char G = pixels[i*4 + 1];
        unsigned char B = pixels[i*4 + 2];
        unsigned char A = pixels[i*4 + 3];
        data[2 + i] = ((unsigned long)A << 24) | ((unsigned long)R << 16) |
                      ((unsigned long)G << 8)  | (unsigned long)B;
    }
    free(pixels);

    *out_data = data;
    *out_size = size;
    return 1;
}

/* ---------- Image rendering (XRender) ---------- */
typedef struct {
    char *key;
    Pixmap pm;
    Picture pic;
    int w, h;
} ImgCacheEntry;

#define IMG_CACHE_MAX 64
static ImgCacheEntry g_img_cache[IMG_CACHE_MAX];
static int g_img_cache_n = 0;

static int img_cache_get(Display *dpy, const char *path, int target_w, int target_h,
                          Pixmap *out_pm, Picture *out_pic, int *out_w, int *out_h) {
    char key[512];
    snprintf(key, sizeof key, "%s@%dx%d", path, target_w, target_h);
    for (int i = 0; i < g_img_cache_n; i++) {
        if (!strcmp(g_img_cache[i].key, key)) {
            *out_pm  = g_img_cache[i].pm;
            *out_pic = g_img_cache[i].pic;
            *out_w   = g_img_cache[i].w;
            *out_h   = g_img_cache[i].h;
            return 1;
        }
    }
    if (g_img_cache_n >= IMG_CACHE_MAX) return 0;

    unsigned long *src = NULL, src_size = 0;
    if (!read_png_to_icon(path, &src, &src_size)) return 0;

    int w = (int)src[0];
    int h = (int)src[1];
    int tw = target_w > 0 ? target_w : w;
    int th = target_h > 0 ? target_h : h;

    int scr = DefaultScreen(dpy);
    Visual *vis = DefaultVisual(dpy, scr);

    /* Пиксели: BGRA, premultiplied (для XRender ARGB32) */
    char *px = calloc((size_t)tw * th * 4, 1);
    for (int dy = 0; dy < th; dy++) {
        int sy = dy * h / th;
        for (int dx = 0; dx < tw; dx++) {
            int sx = dx * w / tw;
            unsigned long v = src[2 + sy * w + sx];
            unsigned char A = (v >> 24) & 0xFF;
            unsigned char R = (v >> 16) & 0xFF;
            unsigned char G = (v >> 8)  & 0xFF;
            unsigned char B = v & 0xFF;
            unsigned int Rp = R * A / 255;
            unsigned int Gp = G * A / 255;
            unsigned int Bp = B * A / 255;
            int off = (dy * tw + dx) * 4;
            px[off + 0] = (char)Bp;
            px[off + 1] = (char)Gp;
            px[off + 2] = (char)Rp;
            px[off + 3] = (char)A;
        }
    }
    free(src);

    Pixmap pm = XCreatePixmap(dpy, RootWindow(dpy, scr), tw, th, 32);
    XImage *xi = XCreateImage(dpy, vis, 32, ZPixmap, 0, px, tw, th, 32, 0);
    GC gc = XCreateGC(dpy, pm, 0, NULL);
    XPutImage(dpy, pm, gc, xi, 0, 0, 0, 0, tw, th);
    XFreeGC(dpy, gc);
    XDestroyImage(xi);

    XRenderPictFormat *fmt = XRenderFindStandardFormat(dpy, PictStandardARGB32);
    Picture pic = XRenderCreatePicture(dpy, pm, fmt, 0, NULL);

    g_img_cache[g_img_cache_n].key = strdup(key);
    g_img_cache[g_img_cache_n].pm  = pm;
    g_img_cache[g_img_cache_n].pic = pic;
    g_img_cache[g_img_cache_n].w   = tw;
    g_img_cache[g_img_cache_n].h   = th;
    g_img_cache_n++;

    *out_pm  = pm;
    *out_pic = pic;
    *out_w   = tw;
    *out_h   = th;
    return 1;
}

static Value bi_ui_draw_image(Env *e, Value *a, int n) {
    (void)e;
    if (n < 4 || n > 6 || a[0].kind != V_WINDOW || a[3].kind != V_STR)
        lolli_throw_str("ui.draw_image(win, x, y, path, [w, h])");
    ObjWindow *ow = a[0].window;
    Display *dpy = (Display*)ow->dpy;
    int x = (int)v_to_int(a[1]);
    int y = (int)v_to_int(a[2]);
    const char *path = a[3].str->chars;
    int tw = (n >= 5) ? (int)v_to_int(a[4]) : 0;
    int th = (n >= 6) ? (int)v_to_int(a[5]) : 0;

    Pixmap pm; Picture pic; int w, h;
    if (!img_cache_get(dpy, path, tw, th, &pm, &pic, &w, &h)) return v_bool(false);

    int scr = DefaultScreen(dpy);
    Visual *vis = DefaultVisual(dpy, scr);
    XRenderPictFormat *dst_fmt = XRenderFindVisualFormat(dpy, vis);
    Picture dst_pic = XRenderCreatePicture(dpy, (Drawable)ow->backbuf, dst_fmt, 0, NULL);
    XRenderComposite(dpy, PictOpOver, pic, None, dst_pic, 0, 0, 0, 0, x, y, w, h);
    XRenderFreePicture(dpy, dst_pic);
    return v_bool(true);
}

static Value bi_ui_set_icon(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2 || a[0].kind != V_WINDOW) lolli_throw_str("ui.set_icon(win, path_or_list)");
    ObjWindow *ow = a[0].window;
    Display *dpy = (Display*)ow->dpy;
    Window win = (Window)ow->win;

    unsigned long *total = NULL;
    unsigned long total_size = 0;
    int count = 0;

    if (a[1].kind == V_STR) {
        unsigned long *data = NULL, size = 0;
        if (read_png_to_icon(a[1].str->chars, &data, &size)) {
            total = data; total_size = size; count = 1;
        }
    } else if (a[1].kind == V_LIST) {
        for (int i = 0; i < a[1].list->len; i++) {
            Value p = a[1].list->items[i];
            if (p.kind != V_STR) continue;
            unsigned long *data = NULL, size = 0;
            if (!read_png_to_icon(p.str->chars, &data, &size)) continue;
            unsigned long *new_total = realloc(total, (total_size + size) * sizeof(unsigned long));
            if (!new_total) { free(data); free(total); return v_bool(false); }
            total = new_total;
            memcpy(total + total_size, data, size * sizeof(unsigned long));
            total_size += size;
            free(data);
            count++;
        }
    } else {
        lolli_throw_str("ui.set_icon(win, path_or_list)");
    }

    if (!total || count == 0) {
        free(total);
        return v_bool(false);
    }

    Atom net_wm_icon = XInternAtom(dpy, "_NET_WM_ICON", False);
    XChangeProperty(dpy, win, net_wm_icon, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char*)total, (int)total_size);
    XFlush(dpy);
    free(total);
    return v_bool(true);
}

static Value bi_ui_present(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_WINDOW) lolli_throw_str("ui.present(win)");
    ObjWindow *ow = a[0].window;
    if (ow->closed) return v_null();
    Display *dpy = (Display*)ow->dpy;
    XCopyArea(dpy, (Pixmap)ow->backbuf, (Window)ow->win, (GC)ow->gc,
              0, 0, ow->width, ow->height, 0, 0);
    XFlush(dpy);
    return v_null();
}

static Value bi_ui_close(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_WINDOW) lolli_throw_str("ui.close(win)");
    ObjWindow *ow = a[0].window;
    if (!ow->closed) {
        Display *dpy = (Display*)ow->dpy;
        int scr = DefaultScreen(dpy);
        if (ow->xft_colors) {
            XftColorCacheEntry *cc = (XftColorCacheEntry*)ow->xft_colors;
            for (int i = 0; i < ow->ncolors; i++)
                XftColorFree(dpy, DefaultVisual(dpy, scr), DefaultColormap(dpy, scr), &cc[i].color);
            free(ow->xft_colors);
            ow->xft_colors = NULL;
        }
        if (ow->xft_draw) { XftDrawDestroy((XftDraw*)ow->xft_draw); ow->xft_draw = NULL; }
        if (ow->xft_font) { XftFontClose(dpy, (XftFont*)ow->xft_font); ow->xft_font = NULL; }
        XFreeGC(dpy, (GC)ow->gc);
        XFreePixmap(dpy, (Pixmap)ow->backbuf);
        if (ow->fontset) XFreeFontSet(dpy, (XFontSet)ow->fontset);
        XDestroyWindow(dpy, (Window)ow->win);
        XCloseDisplay(dpy);
        ow->closed = true;
    }
    return v_null();
}

/* ---------- call_builtin_method ---------- */
Value call_builtin_method(Value obj, const char *method, Value *args, int nargs) {
    if (obj.kind == V_MODULE) {
        ObjModule *mod = obj.module;
        for (int i = 0; i < mod->len; i++)
            if (!strcmp(mod->entries[i].name, method))
                return mod->entries[i].fn(NULL, args, nargs);
        lolli_throw_str("unknown module method");
    }
    if (obj.kind == V_STRUCT) return ffi_struct_method(obj, method, args, nargs);

    Value res = v_null();
    if (obj.kind == V_BYTES) {
        ObjBytes *b = obj.bytes;
        if (!strcmp(method, "len")) res = v_int(b->len);
        else if (!strcmp(method, "to_hex")) res = bytes_to_hex(b);
        else if (!strcmp(method, "to_str")) res = v_strn((const char*)b->data, b->len);
        else if (!strcmp(method, "get")) {
            if (nargs != 1) lolli_throw_str("b.get(i)");
            long long i = v_to_int(args[0]);
            if (i < 0 || i >= b->len) lolli_throw_str("index out of range");
            res = v_int(b->data[i]);
        } else if (!strcmp(method, "set")) {
            if (nargs != 2) lolli_throw_str("b.set(i, v)");
            long long i = v_to_int(args[0]);
            if (i < 0 || i >= b->len) lolli_throw_str("index out of range");
            b->data[i] = (unsigned char)(v_to_int(args[1]) & 0xFF);
        } else if (!strcmp(method, "push")) {
            if (nargs != 1) lolli_throw_str("b.push(v)");
            bytes_push_byte(b, (unsigned char)(v_to_int(args[0]) & 0xFF));
        } else if (!strcmp(method, "slice")) {
            if (nargs < 1 || nargs > 2) lolli_throw_str("b.slice(start, [end])");
            long long st = v_to_int(args[0]);
            long long en = (nargs == 2) ? v_to_int(args[1]) : b->len;
            if (st < 0) st = 0;
            if (en > b->len) en = b->len;
            if (en < st) en = st;
            res = v_bytes(b->data + st, (int)(en - st));
        } else if (!strcmp(method, "concat")) {
            if (nargs != 1 || args[0].kind != V_BYTES) lolli_throw_str("b.concat(other)");
            int total = b->len + args[0].bytes->len;
            unsigned char *buf = malloc(total > 0 ? total : 1);
            memcpy(buf, b->data, b->len);
            memcpy(buf + b->len, args[0].bytes->data, args[0].bytes->len);
            res = v_bytes(buf, total);
            free(buf);
        } else lolli_throw_str("unknown bytes method");
    } else if (obj.kind == V_LIST) {
        if (!strcmp(method, "push")) {
            if (nargs != 1) lolli_throw_str("push expects 1 arg");
            bi_push(NULL, (Value[]){obj, args[0]}, 2);
        } else if (!strcmp(method, "len")) res = v_int(obj.list->len);
        else if (!strcmp(method, "pop")) {
            if (obj.list->len == 0) res = v_null();
            else res = obj.list->items[--obj.list->len];
        } else lolli_throw_str("unknown list method");
    } else if (obj.kind == V_STR) {
        const char *s = obj.str->chars;
        if (!strcmp(method, "len")) res = v_int(obj.str->len);
        else if (!strcmp(method, "slice")) {
            if (nargs < 1 || nargs > 2) lolli_throw_str("slice(start, [end])");
            long long st = v_to_int(args[0]);
            long long en = (nargs == 2) ? v_to_int(args[1]) : obj.str->len;
            if (st < 0) st = 0;
            if (en > obj.str->len) en = obj.str->len;
            if (en < st) en = st;
            res = v_strn(s + st, (int)(en - st));
        } else if (!strcmp(method, "split")) {
            if (nargs != 1 || args[0].kind != V_STR) lolli_throw_str("split(str)");
            Value lst = v_list(); push_root(lst);
            const char *delim = args[0].str->chars;
            size_t dl = strlen(delim);
            if (dl == 0) bi_push(NULL, (Value[]){lst, obj}, 2);
            else {
                const char *start = s, *m;
                while ((m = strstr(start, delim)) != NULL) {
                    Value p = v_strn(start, (int)(m - start)); push_root(p);
                    bi_push(NULL, (Value[]){lst, p}, 2);
                    pop_root();
                    start = m + dl;
                }
                Value p = v_str(start); push_root(p);
                bi_push(NULL, (Value[]){lst, p}, 2);
                pop_root();
            }
            res = lst; pop_root();
        } else if (!strcmp(method, "contains")) {
            if (nargs != 1 || args[0].kind != V_STR) lolli_throw_str("contains(sub)");
            res = v_bool(strstr(s, args[0].str->chars) != NULL);
        } else if (!strcmp(method, "find")) {
            if (nargs != 1 || args[0].kind != V_STR) lolli_throw_str("find(sub)");
            const char *p = strstr(s, args[0].str->chars);
            res = v_int(p ? (long long)(p - s) : -1);
        } else if (!strcmp(method, "starts_with")) {
            if (nargs != 1 || args[0].kind != V_STR) lolli_throw_str("starts_with(sub)");
            res = v_bool(strncmp(s, args[0].str->chars, strlen(args[0].str->chars)) == 0);
        } else if (!strcmp(method, "ends_with")) {
            if (nargs != 1 || args[0].kind != V_STR) lolli_throw_str("ends_with(sub)");
            size_t sl = strlen(s), pl = strlen(args[0].str->chars);
            res = v_bool(pl <= sl && strcmp(s + sl - pl, args[0].str->chars) == 0);
        } else if (!strcmp(method, "upper")) {
            char *cc = strdup(s); for (char *p = cc; *p; p++) *p = toupper((unsigned char)*p);
            res = v_str(cc); free(cc);
        } else if (!strcmp(method, "lower")) {
            char *cc = strdup(s); for (char *p = cc; *p; p++) *p = tolower((unsigned char)*p);
            res = v_str(cc); free(cc);
        } else if (!strcmp(method, "trim")) {
            const char *st = s; while (*st && isspace((unsigned char)*st)) st++;
            const char *en = st + strlen(st);
            while (en > st && isspace((unsigned char)en[-1])) en--;
            res = v_strn(st, (int)(en - st));
        } else if (!strcmp(method, "replace")) {
            if (nargs != 2 || args[0].kind != V_STR || args[1].kind != V_STR) lolli_throw_str("replace(old, new)");
            const char *needle = args[0].str->chars, *repl = args[1].str->chars;
            size_t nl = strlen(needle), rl = strlen(repl);
            if (nl == 0) res = v_str(s);
            else {
                char *buf = NULL; size_t cap = 0;
                FILE *mem = open_memstream(&buf, &cap);
                const char *cur = s, *p;
                while ((p = strstr(cur, needle)) != NULL) {
                    fwrite(cur, 1, p - cur, mem); fwrite(repl, 1, rl, mem); cur = p + nl;
                }
                fputs(cur, mem); fclose(mem);
                res = v_str(buf); free(buf);
            }
        } else lolli_throw_str("unknown str method");
    } else if (obj.kind == V_FILE) {
        if (obj.file->closed) lolli_throw_str("file is closed");
        if (!strcmp(method, "read")) {
            fseek(obj.file->fp, 0, SEEK_END); long sz = ftell(obj.file->fp); fseek(obj.file->fp, 0, SEEK_SET);
            char *buf = malloc(sz + 1);
            if (!buf) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
            if (fread(buf, 1, sz, obj.file->fp) != (size_t)sz) {}
            buf[sz] = 0; res = v_str(buf); free(buf);
        } else if (!strcmp(method, "readline")) {
            char buf[4096];
            if (!fgets(buf, sizeof buf, obj.file->fp)) res = v_null();
            else { size_t l = strlen(buf); while (l > 0 && (buf[l-1]=='\n'||buf[l-1]=='\r')) buf[--l]=0; res = v_str(buf); }
        } else if (!strcmp(method, "size")) {
            long cur = ftell(obj.file->fp); fseek(obj.file->fp, 0, SEEK_END);
            long sz = ftell(obj.file->fp); fseek(obj.file->fp, cur, SEEK_SET);
            res = v_int(sz);
        } else if (!strcmp(method, "write")) {
            if (nargs != 1 || args[0].kind != V_STR) lolli_throw_str("write(str)");
            fwrite(args[0].str->chars, 1, args[0].str->len, obj.file->fp);
        } else if (!strcmp(method, "seek")) {
            if (nargs < 1) lolli_throw_str("seek(off, [whence])");
            long off = (long)v_to_int(args[0]);
            int wh = (nargs >= 2) ? (int)v_to_int(args[1]) : 0;
            res = v_bool(fseek(obj.file->fp, off, wh) == 0);
        } else if (!strcmp(method, "tell")) res = v_int((long long)ftell(obj.file->fp));
        else if (!strcmp(method, "read_chunk")) {
            if (nargs != 1) lolli_throw_str("read_chunk(n)");
            long nn = (long)v_to_int(args[0]);
            if (nn <= 0) res = v_str("");
            else {
                char *buf = malloc(nn);
                size_t got = fread(buf, 1, nn, obj.file->fp);
                res = v_strn(buf, (int)got); free(buf);
            }
        } else if (!strcmp(method, "read_byte")) {
            int c = fgetc(obj.file->fp);
            res = (c == EOF) ? v_null() : v_int(c);
        } else if (!strcmp(method, "read_bytes")) {
            if (nargs != 1) lolli_throw_str("read_bytes(n)");
            long nn = (long)v_to_int(args[0]);
            if (nn <= 0) res = v_bytes_empty();
            else {
                unsigned char *buf = malloc(nn);
                size_t got = fread(buf, 1, nn, obj.file->fp);
                res = v_bytes(buf, (int)got); free(buf);
            }
        } else if (!strcmp(method, "write_bytes")) {
            if (nargs != 1 || args[0].kind != V_BYTES) lolli_throw_str("write_bytes(b)");
            fwrite(args[0].bytes->data, 1, args[0].bytes->len, obj.file->fp);
        } else if (!strcmp(method, "close")) {
            fclose(obj.file->fp); obj.file->fp = NULL; obj.file->closed = true;
        } else lolli_throw_str("unknown file method");
    } else {
        lolli_throw_str("cannot call method on value");
    }
    return res;
}

/* ---------- Interpreter: eval / exec ---------- */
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
                res = v_bytes(buf, total); free(buf);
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
            if (v_to_int(r) == 0) lolli_throw_str("division by zero");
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

Value call_value(Value f, Value *args, int nargs) {
    if (f.kind == V_NATIVE) return f.native->fn(NULL, args, nargs);
    if (f.kind == V_FN) {
        ObjFn *fn = f.fn;
        if (nargs != fn->nparams) lolli_throw_str("invalid number of arguments");
        g_call_depth++;
        if (fn->code) {
            Env *call = env_new(fn->closure);
            Env *prev = t_current_env; t_current_env = call;
            for (int i = 0; i < nargs; i++) env_define(call, fn->params[i], args[i]);
            Value ret = vm_run(fn->code, call, vm.globals);
            t_current_env = prev;
            g_call_depth--;
            return ret;
        }
        Env *call = env_new(fn->closure);
        Env *prev = t_current_env; t_current_env = call;
        for (int i = 0; i < nargs; i++) env_define(call, fn->params[i], args[i]);
        Value ret = v_null();
        exec_block(call, fn->body, &ret);
        t_current_env = prev;
        g_call_depth--;
        return ret;
    }
        fprintf(stderr, "[debug] cannot call: f.kind=%d (%s), nargs=%d\n",
            (int)f.kind, v_typename(f), nargs);
    if (f.kind == V_INT)   fprintf(stderr, "[debug]   f.i=%lld\n", f.i);
    if (f.kind == V_STR)   fprintf(stderr, "[debug]   f.str='%s'\n", f.str->chars);
    if (f.kind == V_BOOL)  fprintf(stderr, "[debug]   f.b=%d\n", (int)f.b);
    if (f.kind == V_FLOAT) fprintf(stderr, "[debug]   f.f=%g\n", f.f);
    if (f.kind == V_NULL)  fprintf(stderr, "[debug]   f=null\n");
    lolli_throw_str("cannot call value");
    return v_null();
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
    Value r = call_builtin_method(obj, n->sval, args, na);
    if (na > 0) { for (int i = 0; i < na; i++) pop_root(); free(args); }
    pop_root();
    return r;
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
            if (!v) lolli_throw_str("undefined variable");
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
                if (i < 0 || i >= c.list->len) lolli_throw_str("index out of range");
                res = c.list->items[i];
            } else if (c.kind == V_MAP) {
                res = map_get_export(c, ix);
            } else if (c.kind == V_STR) {
                long long i = v_to_int(ix);
                long long ln = (long long)strlen(c.str->chars);
                if (i < 0 || i >= ln) lolli_throw_str("index out of range");
                char buf[2] = { c.str->chars[i], 0 };
                res = v_str(buf);
            } else if (c.kind == V_BYTES) {
                long long i = v_to_int(ix);
                if (i < 0 || i >= c.bytes->len) lolli_throw_str("index out of range");
                res = v_int(c.bytes->data[i]);
            } else lolli_throw_str("cannot index value");
            pop_root(); pop_root(); return res;
        }
        case N_FN: {
            ObjFn *f = gc_alloc(sizeof(ObjFn), OBJ_FN);
            f->name = n->sval; f->params = n->params; f->nparams = n->nparams;
            f->body = n->a; f->closure = env; f->code = NULL;
            Value v = {0}; v.kind = V_FN; v.fn = f; return v;
        }
        default:
            fprintf(stderr, "lolli: unsupported expr kind %d\n", n->kind); exit(1);
    }
}

static Signal exec_stmt(Env *env, Node *n, Value *retval) {
    if (vm.num_objects > vm.max_objects) gc_collect();
    switch (n->kind) {
        case N_TRY: {
            TryCatch tc;
            int saved_depth = g_call_depth;
            tc.prev = current_try;
            current_try = &tc;
            if (setjmp(tc.env) == 0) {
                Signal s = exec_stmt(env, n->a, retval);
                current_try = tc.prev;
                return s;
            } else {
                current_try = tc.prev;
                g_call_depth = saved_depth;
                Env *catch_env = env_new(env);
                env_define(catch_env, n->sval, current_error);
                return exec_stmt(catch_env, n->b, retval);
            }
        }
        case N_THROW: {
            Value err = eval(env, n->a);
            lolli_throw(err);
            return SIG_NORMAL;
        }
        case N_IMPORT: {
            FILE *f = fopen(n->sval, "rb");
            if (!f) lolli_throw_str("cannot import file");
            fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
            char *buf = malloc(sz + 1);
            if (!buf) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
            if (fread(buf, 1, sz, f) != (size_t)sz) {}
            buf[sz] = 0; fclose(f);
            Arena *a = arena_new();
            LexResult lr = lolli_lex(a, buf);
            Node *prog = lolli_parse(a, lr.toks, lr.ntok);
            Env *prev = t_current_env; t_current_env = vm.global_env;
            exec_block(vm.global_env, prog, retval);
            t_current_env = prev;
            free(buf);
            return SIG_NORMAL;
        }
        case N_USE: {
            Value v = eval(env, n->a); push_root(v);
            Env *use_env = env_new(env);
            env_define(use_env, n->sval, v);
            Signal s = exec_stmt(use_env, n->b, retval);
            if (v.kind == V_FILE && !v.file->closed) {
                if (v.file->fp) fclose(v.file->fp);
                v.file->fp = NULL;
                v.file->closed = true;
            }
            pop_root();
            return s;
        }
        case N_LET: {
            Value v = eval(env, n->a); push_root(v);
            env_define(env, n->sval, v); pop_root();
            return SIG_NORMAL;
        }
        case N_ASSIGN: {
            Value v = eval(env, n->b); push_root(v);
            if (n->a->kind == N_IDENT) env_assign(env, n->a->sval, v);
            else if (n->a->kind == N_INDEX) {
                Value c = eval(env, n->a->a); push_root(c);
                Value ix = eval(env, n->a->b); push_root(ix);
                if (c.kind == V_LIST) {
                    long long i = v_to_int(ix);
                    if (i < 0 || i >= c.list->len) lolli_throw_str("index out of range");
                    c.list->items[i] = v;
                } else if (c.kind == V_MAP) {
                    map_set(c.map, ix, v);
                } else if (c.kind == V_BYTES) {
                    long long i = v_to_int(ix);
                    if (i < 0 || i >= c.bytes->len) lolli_throw_str("index out of range");
                    c.bytes->data[i] = (unsigned char)(v_to_int(v) & 0xFF);
                } else lolli_throw_str("cannot assign to index");
                pop_root(); pop_root();
            } else lolli_throw_str("invalid assignment target");
            pop_root(); return SIG_NORMAL;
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
                    Env *prev = t_current_env; t_current_env = loop;
                    env_define(loop, n->sval, v_int(i));
                    Signal s = exec_stmt(loop, n->b, retval);
                    t_current_env = prev;
                    if (s == SIG_BREAK) break;
                    if (s == SIG_CONTINUE) continue;
                    if (s == SIG_RETURN) { pop_root(); return SIG_RETURN; }
                }
            } else if (it.kind == V_LIST) {
                for (int i = 0; i < it.list->len; i++) {
                    Env *loop = env_new(env);
                    Env *prev = t_current_env; t_current_env = loop;
                    env_define(loop, n->sval, it.list->items[i]);
                    Signal s = exec_stmt(loop, n->b, retval);
                    t_current_env = prev;
                    if (s == SIG_BREAK) break;
                    if (s == SIG_CONTINUE) continue;
                    if (s == SIG_RETURN) { pop_root(); return SIG_RETURN; }
                }
            } else if (it.kind == V_BYTES) {
                for (int i = 0; i < it.bytes->len; i++) {
                    Env *loop = env_new(env);
                    Env *prev = t_current_env; t_current_env = loop;
                    env_define(loop, n->sval, v_int(it.bytes->data[i]));
                    Signal s = exec_stmt(loop, n->b, retval);
                    t_current_env = prev;
                    if (s == SIG_BREAK) break;
                    if (s == SIG_CONTINUE) continue;
                    if (s == SIG_RETURN) { pop_root(); return SIG_RETURN; }
                }
            } else if (it.kind == V_STR) {
                for (int i = 0; i < it.str->len; i++) {
                    Env *loop = env_new(env);
                    Env *prev = t_current_env; t_current_env = loop;
                    char ch[2] = { it.str->chars[i], 0 };
                    env_define(loop, n->sval, v_str(ch));
                    Signal s = exec_stmt(loop, n->b, retval);
                    t_current_env = prev;
                    if (s == SIG_BREAK) break;
                    if (s == SIG_CONTINUE) continue;
                    if (s == SIG_RETURN) { pop_root(); return SIG_RETURN; }
                }
            } else if (it.kind == V_MAP) {
                for (int i = 0; i < it.map->len; i++) {
                    Env *loop = env_new(env);
                    Env *prev = t_current_env; t_current_env = loop;
                    Value pair = v_list(); push_root(pair);
                    bi_push(NULL, (Value[]){pair, it.map->entries[i].key}, 2);
                    bi_push(NULL, (Value[]){pair, it.map->entries[i].val}, 2);
                    env_define(loop, n->sval, pair);
                    Signal s = exec_stmt(loop, n->b, retval);
                    t_current_env = prev;
                    pop_root();
                    if (s == SIG_BREAK) break;
                    if (s == SIG_CONTINUE) continue;
                    if (s == SIG_RETURN) { pop_root(); return SIG_RETURN; }
                }
            } else lolli_throw_str("for: value is not iterable");
            pop_root(); return SIG_NORMAL;
        }
        case N_BREAK:    return SIG_BREAK;
        case N_CONTINUE: return SIG_CONTINUE;
        case N_RETURN:
            if (n->a) *retval = eval(env, n->a);
            else *retval = v_null();
            return SIG_RETURN;
        case N_BLOCK: return exec_block(env, n, retval);
        default:
            fprintf(stderr, "lolli: unsupported stmt kind %d\n", n->kind);
            return SIG_NORMAL;
    }
}

/* ---------- Native registration ---------- */
static Native g_nat_input          = {"input",          0, bi_input};
static Native g_nat_print          = {"print",          0, bi_print};
static Native g_nat_ord            = {"ord",            0, bi_ord};
static Native g_nat_chr            = {"chr",            0, bi_chr};
static Native g_nat_type           = {"type",           0, bi_type};
static Native g_nat_json_parse     = {"json_parse",     0, bi_json_parse};
static Native g_nat_json_stringify = {"json_stringify", 0, bi_json_stringify};
static Native g_nat_open           = {"open",           1, bi_open};
static Native g_nat_str            = {"str",            1, bi_str};
static Native g_nat_write_file     = {"write_file",     2, bi_write_file};
static Native g_nat_gc             = {"gc",             0, bi_gc};

static ModuleEntry fs_mod[] = {
    {"exists",  1, bi_fs_exists},   {"listdir", 1, bi_fs_listdir},
    {"stat",    1, bi_fs_stat},     {"remove",  1, bi_fs_remove},
    {"mkdir",   1, bi_fs_mkdir},    {"cwd",     0, bi_fs_cwd},
    {"chdir",   1, bi_fs_chdir},    {"walk",    1, bi_fs_walk},
};
static ModuleEntry time_mod[] = {
    {"now",   0, bi_time_now}, {"sleep", 1, bi_time_sleep},
};
static ModuleEntry math_mod[] = {
    {"sqrt",1,bi_math_sqrt},{"pow",2,bi_math_pow},
    {"sin",1,bi_math_sin},{"cos",1,bi_math_cos},{"tan",1,bi_math_tan},
    {"floor",1,bi_math_floor},{"ceil",1,bi_math_ceil},{"round",1,bi_math_round},
    {"abs",1,bi_math_abs},{"random",0,bi_math_random},{"random_int",2,bi_math_random_int},
};
static ModuleEntry os_mod[] = {
    {"getenv",1,bi_os_getenv},{"exit",1,bi_os_exit},
    {"exec",   1, bi_os_exec},
};
static ModuleEntry process_mod[] = {
    {"pid",0,bi_process_pid},{"kill",2,bi_process_kill},
    {"list",0,bi_process_list},{"info",1,bi_process_info},
};
static ModuleEntry net_mod[] = {
    {"scan_port",3,bi_net_scan_port},{"scan_range",4,bi_net_scan_range},
};
static ModuleEntry http_mod[] = {{"get",1,bi_http_get}};
static ModuleEntry bytes_mod[] = {
    {"new",0,bi_bytes_new},{"from_str",1,bi_bytes_from_str},
    {"from_hex",1,bi_bytes_from_hex},{"from_int",2,bi_bytes_from_int},
    {"to_int",1,bi_bytes_to_int},
};
static ModuleEntry ui_mod[] = {
    {"create_window",     3, bi_ui_create_window},
    {"poll_event",        1, bi_ui_poll_event},
    {"poll_event_full",   1, bi_ui_poll_event_full},
    {"clear",             4, bi_ui_clear},
    {"draw_rect",         8, bi_ui_draw_rect},
    {"draw_rect_outline", 8, bi_ui_draw_rect_outline},
    {"draw_line",         8, bi_ui_draw_line},
    {"draw_text",         7, bi_ui_draw_text},
    {"measure_text",      2, bi_ui_measure_text},
    {"set_title",         2, bi_ui_set_title},
    {"draw_image",        6, bi_ui_draw_image},
    {"present",           1, bi_ui_present},
    {"close",             1, bi_ui_close},
    {"font_metrics",      1, bi_ui_font_metrics},
    {"set_icon",          2, bi_ui_set_icon},
};
#define ARR_LEN(x) ((int)(sizeof (x) / sizeof (x)[0]))

static void register_globals(Env *g) {
    env_define(g, "fs",      v_module("fs",      fs_mod,      ARR_LEN(fs_mod)));
    env_define(g, "time",    v_module("time",    time_mod,    ARR_LEN(time_mod)));
    env_define(g, "math",    v_module("math",    math_mod,    ARR_LEN(math_mod)));
    env_define(g, "os",      v_module("os",      os_mod,      ARR_LEN(os_mod)));
    env_define(g, "process", v_module("process", process_mod, ARR_LEN(process_mod)));
    env_define(g, "net",     v_module("net",     net_mod,     ARR_LEN(net_mod)));
    env_define(g, "http",    v_module("http",    http_mod,    ARR_LEN(http_mod)));
    env_define(g, "bytes",   v_module("bytes",   bytes_mod,   ARR_LEN(bytes_mod)));
    env_define(g, "ui",      v_module("ui",      ui_mod,      ARR_LEN(ui_mod)));

    ffi_register(g);

    Value v;
    v = (Value){0}; v.kind = V_NATIVE; v.native = &g_nat_input;          env_define(g, "input", v);
    v = (Value){0}; v.kind = V_NATIVE; v.native = &g_nat_print;          env_define(g, "print", v);
    v = (Value){0}; v.kind = V_NATIVE; v.native = &g_nat_ord;            env_define(g, "ord", v);
    v = (Value){0}; v.kind = V_NATIVE; v.native = &g_nat_chr;            env_define(g, "chr", v);
    v = (Value){0}; v.kind = V_NATIVE; v.native = &g_nat_type;           env_define(g, "type", v);
    v = (Value){0}; v.kind = V_NATIVE; v.native = &g_nat_json_parse;     env_define(g, "json_parse", v);
    v = (Value){0}; v.kind = V_NATIVE; v.native = &g_nat_json_stringify; env_define(g, "json_stringify", v);
    v = (Value){0}; v.kind = V_NATIVE; v.native = &g_nat_open;           env_define(g, "open", v);
    v = (Value){0}; v.kind = V_NATIVE; v.native = &g_nat_str;            env_define(g, "str", v);
    v = (Value){0}; v.kind = V_NATIVE; v.native = &g_nat_write_file;     env_define(g, "write_file", v);
    v = (Value){0}; v.kind = V_NATIVE; v.native = &g_nat_gc;             env_define(g, "gc", v);
}

/* ---------- Top-level runners ---------- */
static void ensure_init(void) {
    pthread_once(&g_gil_once, init_gil);
    setlocale(LC_ALL, "");
    XSetLocaleModifiers("");
}

int lolli_run_source(const char *src, const char *name) {
    (void)name;
    ensure_init();
    pthread_mutex_lock(&g_gil);

    if (!vm.global_env) {
        vm.global_env = env_new(NULL);
        register_globals(vm.global_env);
    }

    Arena *arena = arena_new();
    LexResult lr = lolli_lex(arena, src);
    Node *prog = lolli_parse(arena, lr.toks, lr.ntok);
    
    check_prog(prog);

    Env *prev = t_current_env;
    t_current_env = vm.global_env;

    int ok = 0;
    int n_globals = 0;
    Chunk *code = NULL;
#ifdef LOLLI_USE_VM
    code = compile_prog(prog, &ok, &n_globals);
#else
    (void)n_globals; (void)code;
#endif
    if (ok) {
        if (n_globals > vm.capglobals) {
            int newcap = n_globals > 16 ? n_globals : 16;
            vm.globals = realloc(vm.globals, newcap * sizeof(Value));
            for (int i = vm.capglobals; i < newcap; i++) vm.globals[i] = v_null();
            vm.capglobals = newcap;
        }
        if (n_globals > vm.nglobals) vm.nglobals = n_globals;
        (void)vm_run(code, vm.global_env, vm.globals);
    } else {
        Value ret = v_null();
        exec_block(vm.global_env, prog, &ret);
    }

    t_current_env = prev;
    pthread_mutex_unlock(&g_gil);
    return 0;
}

int lolli_run_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "lolli: cannot open %s\n", path); return 1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return 1; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); fprintf(stderr, "lolli: OOM\n"); return 1; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {}
    buf[sz] = 0;
    fclose(f);
    int r = lolli_run_source(buf, path);
    free(buf);
    return r;
}

Value lolli_invoke(Value f, Value *args, int nargs) {
    return call_value(f, args, nargs);
}
void lolli_gc_mark_value(Value v) {
    mark_value(v);
}