#include "lolli.h"
#include <ffi.h>
#include <dlfcn.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>

_Thread_local int g_ffi_last_errno = 0;

#define FFI_MAX_ARGS 64

Value v_ptr(uintptr_t addr) {
    Value v = {0};
    v.kind = V_PTR;
    v.ptr = addr;
    return v;
}

Value v_struct(void) {
    ObjStruct *s = gc_alloc(sizeof(ObjStruct), OBJ_STRUCT);
    s->nfields = 0;
    s->names = NULL;
    s->codes = NULL;
    s->offsets = NULL;
    s->size = 0;
    s->alignment = 1;
    Value v = {0}; v.kind = V_STRUCT; v.strct = s;
    return v;
}

/* ---------- Callbacks (closures) ---------- */
typedef struct ClosureInfo {
    ffi_cif cif;
    ffi_closure *closure;
    void *code;
    Value fn;
    char ret_code;
    char arg_codes[FFI_MAX_ARGS];
    int nargs;
    int freed;
    struct ClosureInfo *next;
} ClosureInfo;

static ClosureInfo *g_closures = NULL;

void ffi_mark_closures(void) {
    for (ClosureInfo *c = g_closures; c; c = c->next) {
        if (!c->freed) lolli_gc_mark_value(c->fn);
    }
}

/* ---------- Type codes ---------- */
static ffi_type *typecode_to_ffi(char c) {
    switch (c) {
        case 'v': return &ffi_type_void;
        case 'b': case 'c': return &ffi_type_sint8;
        case 'B': case '?': return &ffi_type_uint8;
        case 'h': return &ffi_type_sint16;
        case 'H': return &ffi_type_uint16;
        case 'i': return &ffi_type_sint32;
        case 'I': return &ffi_type_uint32;
        case 'l': return &ffi_type_sint64;
        case 'L': return &ffi_type_uint64;
        case 'f': return &ffi_type_float;
        case 'd': return &ffi_type_double;
        case 's': return &ffi_type_pointer;
        case 'p': case '*': return &ffi_type_pointer;
        case 'z': return &ffi_type_uint64;
        case 'Z': return &ffi_type_sint64;
    }
    return NULL;
}

typedef union {
    int8_t   b;
    uint8_t  B;
    int16_t  h;
    uint16_t H;
    int32_t  i;
    uint32_t I;
    int64_t  l;
    uint64_t L;
    float    f;
    double   d;
    void    *p;
} ArgVal;

static int pack_arg(Value v, char code, ArgVal *out) {
    switch (code) {
        case 'b': case 'c': out->b = (int8_t)v_to_int(v);   return 0;
        case 'B': case '?': out->B = (uint8_t)v_truthy(v);  return 0;
        case 'h':           out->h = (int16_t)v_to_int(v);  return 0;
        case 'H':           out->H = (uint16_t)v_to_int(v); return 0;
        case 'i':           out->i = (int32_t)v_to_int(v);  return 0;
        case 'I':           out->I = (uint32_t)v_to_int(v); return 0;
        case 'l':           out->l = (int64_t)v_to_int(v);  return 0;
        case 'L':           out->L = (uint64_t)v_to_int(v); return 0;
        case 'f':           out->f = (float)v_to_double(v); return 0;
        case 'd':           out->d = (double)v_to_double(v);return 0;
        case 's': {
            if (v.kind == V_STR)        out->p = v.str->chars;
            else if (v.kind == V_NULL)  out->p = NULL;
            else if (v.kind == V_PTR)   out->p = (void*)v.ptr;
            else if (v.kind == V_BYTES) out->p = v.bytes->data;
            else lolli_throw_str("ffi: 's' expects string/bytes/ptr/null");
            return 0;
        }
        case 'p': case '*': {
            if (v.kind == V_PTR)        out->p = (void*)v.ptr;
            else if (v.kind == V_NULL)  out->p = NULL;
            else if (v.kind == V_BYTES) out->p = v.bytes->data;
            else if (v.kind == V_STR)   out->p = v.str->chars;
            else                        out->p = (void*)(uintptr_t)v_to_int(v);
            return 0;
        }
        case 'z': out->L = (uint64_t)v_to_int(v); return 0;
        case 'Z': out->l = (int64_t)v_to_int(v);  return 0;
    }
    return -1;
}

static Value unpack_ret(ArgVal *r, char code) {
    switch (code) {
        case 'v': return v_null();
        case 'b': case 'c': return v_int(r->b);
        case 'B': case '?': return v_int(r->B);
        case 'h': return v_int(r->h);
        case 'H': return v_int(r->H);
        case 'i': return v_int(r->i);
        case 'I': return v_int(r->I);
        case 'l': return v_int(r->l);
        case 'L': return v_int((long long)r->L);
        case 'f': return v_float(r->f);
        case 'd': return v_float(r->d);
        case 's': return r->p ? v_str((char*)r->p) : v_null();
        case 'z': return v_int((long long)r->L);
        case 'Z': return v_int((long long)r->l);
        case 'p': case '*': return v_ptr((uintptr_t)r->p);
    }
    return v_null();
}

/* ---------- ffi.call ---------- */
static Value bi_ffi_call(Env *e, Value *a, int n) {
    (void)e;
    if (n < 4) lolli_throw_str("ffi.call(handle, name, ret_type, arg_types, args...)");
    if (a[2].kind != V_STR || a[2].str->len != 1) lolli_throw_str("ret_type must be 1-char");
    if (a[3].kind != V_LIST) lolli_throw_str("arg_types must be a list");

    char ret_code = a[2].str->chars[0];
    int ntypes = a[3].list->len;
    int nargs  = n - 4;
    if (ntypes != nargs) lolli_throw_str("arg_types count != args count");
    if (nargs > FFI_MAX_ARGS) lolli_throw_str("too many args");

    void *fn = NULL;
    if (a[0].kind == V_PTR) {
        void *h = (void*)a[0].ptr;
        if (a[1].kind == V_STR) {
            fn = dlsym(h, a[1].str->chars);
            if (!fn) { const char *err = dlerror(); lolli_throw(v_str(err ? err : "dlsym failed")); }
        } else if (a[1].kind == V_NULL) {
            fn = h;
        } else {
            lolli_throw_str("name must be str or null");
        }
    } else {
        lolli_throw_str("handle must be ptr");
    }

    ffi_type *atypes[FFI_MAX_ARGS];
    char codes[FFI_MAX_ARGS];
    for (int i = 0; i < ntypes; i++) {
        Value tv = a[3].list->items[i];
        if (tv.kind != V_STR || tv.str->len < 1) lolli_throw_str("arg type must be str");
        char c = tv.str->chars[0];
        ffi_type *ft = typecode_to_ffi(c);
        if (!ft) lolli_throw_str("unknown arg type");
        atypes[i] = ft;
        codes[i] = c;
    }

    ffi_cif cif;
    ffi_type *rft = typecode_to_ffi(ret_code);
    if (!rft) lolli_throw_str("unknown ret type");
    if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, nargs, rft, atypes) != FFI_OK)
        lolli_throw_str("ffi_prep_cif failed");

    ArgVal argbuf[FFI_MAX_ARGS];
    void *argptrs[FFI_MAX_ARGS];
    memset(argbuf, 0, sizeof(argbuf));
    for (int i = 0; i < nargs; i++) {
        if (pack_arg(a[4+i], codes[i], &argbuf[i]) != 0)
            lolli_throw_str("bad arg");
        argptrs[i] = &argbuf[i];
    }

    ArgVal ret;
    memset(&ret, 0, sizeof(ret));

    errno = 0;
    ffi_call(&cif, FFI_FN(fn), &ret, argptrs);
    g_ffi_last_errno = errno;

    return unpack_ret(&ret, ret_code);
}

/* ---------- ffi.load / sym / errno / sizeof ---------- */
static Value bi_ffi_load(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("ffi.load(path)");
    void *h = dlopen(a[0].str->chars, RTLD_LAZY | RTLD_GLOBAL);
    if (!h) {
        const char *err = dlerror();
        lolli_throw(v_str(err ? err : "dlopen failed"));
    }
    return v_ptr((uintptr_t)h);
}

static Value bi_ffi_sym(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2 || a[0].kind != V_PTR || a[1].kind != V_STR)
        lolli_throw_str("ffi.sym(handle, name)");
    void *fn = dlsym((void*)a[0].ptr, a[1].str->chars);
    if (!fn) { const char *err = dlerror(); lolli_throw(v_str(err ? err : "dlsym failed")); }
    return v_ptr((uintptr_t)fn);
}

static Value bi_ffi_errno(Env *e, Value *a, int n) {
    (void)e; (void)a; (void)n;
    return v_int(g_ffi_last_errno);
}

static Value bi_ffi_set_errno(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) lolli_throw_str("ffi.set_errno(n)");
    errno = (int)v_to_int(a[0]);
    return v_null();
}

static Value bi_ffi_sizeof(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR || a[0].str->len < 1)
        lolli_throw_str("ffi.sizeof(type)");
    switch (a[0].str->chars[0]) {
        case 'v': return v_int(0);
        case 'b': case 'B': case 'c': case '?': return v_int(1);
        case 'h': case 'H': return v_int(2);
        case 'i': case 'I': case 'f': return v_int(4);
        case 'l': case 'L': case 'd': return v_int(8);
        case 's': case 'p': case '*': return v_int((long long)sizeof(void*));
        case 'z': case 'Z': return v_int((long long)sizeof(size_t));
    }
    lolli_throw_str("unknown type");
    return v_null();
}

/* ---------- Closure trampoline ---------- */
typedef char *(*demangle_fn_t)(const char *mangled, char *buf, size_t *len, int *status);

static demangle_fn_t g_demangle_fn = NULL;
static int g_demangle_loaded = 0;

static void ensure_demangle(void) {
    if (g_demangle_loaded) return;
    g_demangle_loaded = 1;
    void *h = dlopen("libstdc++.so.6", RTLD_LAZY | RTLD_GLOBAL);
    if (!h) h = dlopen("libstdc++.so",   RTLD_LAZY | RTLD_GLOBAL);
    if (!h) h = dlopen("libc++abi.so.1", RTLD_LAZY | RTLD_GLOBAL);
    if (!h) h = dlopen("libc++abi.so",   RTLD_LAZY | RTLD_GLOBAL);
    if (h) g_demangle_fn = (demangle_fn_t)dlsym(h, "__cxa_demangle");
}

static Value bi_ffi_load_cxx(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("ffi.load_cxx(path)");
    void *h = dlopen(a[0].str->chars, RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        const char *err = dlerror();
        lolli_throw(v_str(err ? err : "dlopen failed"));
    }
    return v_ptr((uintptr_t)h);
}

static Value bi_ffi_demangle(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_STR) lolli_throw_str("ffi.demangle(name)");
    const char *mangled = a[0].str->chars;

    /* Быстрый путь: если имя не похоже на mangled — вернуть как есть */
    if (!(mangled[0] == '_' && mangled[1] == 'Z') &&
        !(mangled[0] == '_' && mangled[1] == '_' && mangled[2] == 'Z')) {
        return v_str(mangled);
    }

    ensure_demangle();
    if (!g_demangle_fn) lolli_throw_str("ffi.demangle: __cxa_demangle not found (libstdc++/libc++abi missing)");

    int status = 0;
    char *out = g_demangle_fn(mangled, NULL, NULL, &status);
    if (status != 0 || !out) {
        if (out) free(out);
        return v_null();
    }
    Value v = v_str(out);
    free(out);
    return v;
}

static Value unpack_c_arg(void *p, char code) {
    switch (code) {
        case 'b': case 'c': return v_int(*(int8_t*)p);
        case 'B': case '?': return v_int(*(uint8_t*)p);
        case 'h': return v_int(*(int16_t*)p);
        case 'H': return v_int(*(uint16_t*)p);
        case 'i': return v_int(*(int32_t*)p);
        case 'I': return v_int(*(uint32_t*)p);
        case 'l': return v_int(*(int64_t*)p);
        case 'L': return v_int((long long)*(uint64_t*)p);
        case 'f': return v_float(*(float*)p);
        case 'd': return v_float(*(double*)p);
        case 's': { char *s = *(char**)p; return s ? v_str(s) : v_null(); }
        case 'p': case '*': return v_ptr((uintptr_t)*(void**)p);
        case 'z': return v_int((long long)*(uint64_t*)p);
        case 'Z': return v_int((long long)*(int64_t*)p);
    }
    return v_null();
}

static void pack_c_ret(Value v, char code, void *ret) {
    switch (code) {
        case 'v': break;
        case 'b': case 'c': *(int8_t*)ret  = (int8_t)v_to_int(v); break;
        case 'B': case '?': *(uint8_t*)ret = (uint8_t)v_to_int(v); break;
        case 'h': *(int16_t*)ret  = (int16_t)v_to_int(v); break;
        case 'H': *(uint16_t*)ret = (uint16_t)v_to_int(v); break;
        case 'i': *(int32_t*)ret  = (int32_t)v_to_int(v); break;
        case 'I': *(uint32_t*)ret = (uint32_t)v_to_int(v); break;
        case 'l': *(int64_t*)ret  = (int64_t)v_to_int(v); break;
        case 'L': *(uint64_t*)ret = (uint64_t)v_to_int(v); break;
        case 'f': *(float*)ret  = (float)v_to_double(v); break;
        case 'd': *(double*)ret = (double)v_to_double(v); break;
        case 's': *(char**)ret  = (v.kind == V_STR) ? v.str->chars : NULL; break;
        case 'p': case '*': *(void**)ret = (v.kind == V_PTR) ? (void*)v.ptr : NULL; break;
        case 'z': *(uint64_t*)ret = (uint64_t)v_to_int(v); break;
        case 'Z': *(int64_t*)ret  = (int64_t)v_to_int(v); break;
    }
}

static void closure_trampoline(ffi_cif *cif, void *ret, void **args, void *user_data) {
    ClosureInfo *ci = (ClosureInfo*)user_data;
    if (ci->freed) { memset(ret, 0, cif->rtype->size); return; }

    gil_lock();
    Value largs[FFI_MAX_ARGS];
    for (int i = 0; i < ci->nargs; i++) {
        largs[i] = unpack_c_arg(args[i], ci->arg_codes[i]);
    }
    Value res = lolli_invoke(ci->fn, largs, ci->nargs);
    pack_c_ret(res, ci->ret_code, ret);
    gil_unlock();
}

static Value bi_ffi_closure(Env *e, Value *a, int n) {
    (void)e;
    if (n != 3) lolli_throw_str("ffi.closure(ret_type, arg_types, fn)");
    if (a[0].kind != V_STR || a[0].str->len != 1) lolli_throw_str("ret_type must be 1-char");
    if (a[1].kind != V_LIST) lolli_throw_str("arg_types must be list");
    if (a[2].kind != V_FN && a[2].kind != V_NATIVE) lolli_throw_str("fn must be function");

    char ret_code = a[0].str->chars[0];
    int nargs = a[1].list->len;
    if (nargs > FFI_MAX_ARGS) lolli_throw_str("too many args");

    char codes[FFI_MAX_ARGS];
    ffi_type *atypes[FFI_MAX_ARGS];
    for (int i = 0; i < nargs; i++) {
        Value tv = a[1].list->items[i];
        if (tv.kind != V_STR || tv.str->len < 1) lolli_throw_str("arg type must be str");
        codes[i] = tv.str->chars[0];
        atypes[i] = typecode_to_ffi(codes[i]);
        if (!atypes[i]) lolli_throw_str("unknown arg type");
    }

    ffi_type *rft = typecode_to_ffi(ret_code);
    if (!rft) lolli_throw_str("unknown ret type");

    ClosureInfo *ci = calloc(1, sizeof(ClosureInfo));
    if (!ci) lolli_throw_str("OOM");

    if (ffi_prep_cif(&ci->cif, FFI_DEFAULT_ABI, nargs, rft, atypes) != FFI_OK) {
        free(ci); lolli_throw_str("ffi_prep_cif failed");
    }

    ci->closure = ffi_closure_alloc(sizeof(ffi_closure), &ci->code);
    if (!ci->closure) { free(ci); lolli_throw_str("ffi_closure_alloc failed"); }

    if (ffi_prep_closure_loc(ci->closure, &ci->cif, closure_trampoline, ci, ci->code) != FFI_OK) {
        ffi_closure_free(ci->closure);
        free(ci);
        lolli_throw_str("ffi_prep_closure_loc failed");
    }

    ci->fn = a[2];
    ci->ret_code = ret_code;
    memcpy(ci->arg_codes, codes, nargs);
    ci->nargs = nargs;
    ci->freed = 0;
    ci->next = g_closures;
    g_closures = ci;

    return v_ptr((uintptr_t)ci->code);
}

static Value bi_ffi_free(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_PTR) lolli_throw_str("ffi.free(ptr)");
    void *code = (void*)a[0].ptr;
    for (ClosureInfo *ci = g_closures; ci; ci = ci->next) {
        if (ci->code == code && !ci->freed) {
            ci->freed = 1;
            ffi_closure_free(ci->closure);
            return v_null();
        }
    }
    return v_null();
}

/* ---------- Pointer operations (module "ptr") ---------- */

static void *ptr_arg(Value v) {
    if (v.kind == V_PTR)   return (void*)v.ptr;
    if (v.kind == V_NULL)  return NULL;
    if (v.kind == V_BYTES) return v.bytes->data;
    if (v.kind == V_STR)   return v.str->chars;
    if (v.kind == V_INT)   return (void*)(uintptr_t)v.i;
    lolli_throw_str("expected ptr/bytes/str/null/int");
    return NULL;
}

static Value bi_ptr_alloc(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) lolli_throw_str("ptr.alloc(n)");
    size_t sz = (size_t)v_to_int(a[0]);
    void *p = malloc(sz ? sz : 1);
    if (!p) lolli_throw_str("malloc failed");
    return v_ptr((uintptr_t)p);
}
static Value bi_ptr_free(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_PTR) lolli_throw_str("ptr.free(p)");
    free((void*)a[0].ptr);
    return v_null();
}
static Value bi_ptr_realloc(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2 || a[0].kind != V_PTR) lolli_throw_str("ptr.realloc(p, n)");
    void *np = realloc((void*)a[0].ptr, (size_t)v_to_int(a[1]));
    if (!np) lolli_throw_str("realloc failed");
    return v_ptr((uintptr_t)np);
}
static Value bi_ptr_add(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2) lolli_throw_str("ptr.add(p, n)");
    void *p = ptr_arg(a[0]);
    long long off = v_to_int(a[1]);
    return v_ptr((uintptr_t)((char*)p + off));
}
static Value bi_ptr_diff(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2) lolli_throw_str("ptr.diff(p1, p2)");
    void *p1 = ptr_arg(a[0]);
    void *p2 = ptr_arg(a[1]);
    return v_int((long long)((char*)p1 - (char*)p2));
}
static Value bi_ptr_is_null(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) lolli_throw_str("ptr.is_null(p)");
    if (a[0].kind == V_NULL) return v_bool(true);
    if (a[0].kind == V_PTR)  return v_bool(a[0].ptr == 0);
    return v_bool(false);
}
static Value bi_ptr_copy(Env *e, Value *a, int n) {
    (void)e;
    if (n != 3) lolli_throw_str("ptr.copy(dst, src, n)");
    void *dst = ptr_arg(a[0]);
    void *src = ptr_arg(a[1]);
    size_t cnt = (size_t)v_to_int(a[2]);
    memmove(dst, src, cnt);
    return v_null();
}
static Value bi_ptr_memset(Env *e, Value *a, int n) {
    (void)e;
    if (n != 3) lolli_throw_str("ptr.memset(p, val, n)");
    void *p = ptr_arg(a[0]);
    int val = (int)v_to_int(a[1]);
    size_t cnt = (size_t)v_to_int(a[2]);
    memset(p, val, cnt);
    return v_null();
}
static Value bi_ptr_memcmp(Env *e, Value *a, int n) {
    (void)e;
    if (n != 3) lolli_throw_str("ptr.memcmp(p1, p2, n)");
    void *p1 = ptr_arg(a[0]);
    void *p2 = ptr_arg(a[1]);
    size_t cnt = (size_t)v_to_int(a[2]);
    return v_int(memcmp(p1, p2, cnt));
}

#define PTR_GETTER(name, ctype, conv) \
    static Value bi_ptr_##name(Env *e, Value *a, int n) { \
        (void)e; \
        if (n != 1) lolli_throw_str("ptr." #name "(p)"); \
        void *p = ptr_arg(a[0]); \
        return conv(*(ctype*)p); \
    }

PTR_GETTER(get_u8,  uint8_t,  v_int)
PTR_GETTER(get_i8,  int8_t,   v_int)
PTR_GETTER(get_u16, uint16_t, v_int)
PTR_GETTER(get_i16, int16_t,  v_int)
PTR_GETTER(get_u32, uint32_t, v_int)
PTR_GETTER(get_i32, int32_t,  v_int)
PTR_GETTER(get_u64, uint64_t, v_int)
PTR_GETTER(get_i64, int64_t,  v_int)
PTR_GETTER(get_f32, float,    v_float)
PTR_GETTER(get_f64, double,   v_float)

static Value bi_ptr_get_ptr(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) lolli_throw_str("ptr.get_ptr(p)");
    return v_ptr((uintptr_t)*(void**)ptr_arg(a[0]));
}
static Value bi_ptr_get_str(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1) lolli_throw_str("ptr.get_str(p)");
    char *s = (char*)ptr_arg(a[0]);
    if (!s) return v_null();
    int len = 0;
    while (len < 65536 && s[len]) len++;
    return v_strn(s, len);
}
static Value bi_ptr_get_bytes(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2) lolli_throw_str("ptr.get_bytes(p, n)");
    void *p = ptr_arg(a[0]);
    size_t cnt = (size_t)v_to_int(a[1]);
    return v_bytes((unsigned char*)p, (int)cnt);
}

#define PTR_SETTER(name, ctype) \
    static Value bi_ptr_##name(Env *e, Value *a, int n) { \
        (void)e; \
        if (n != 2) lolli_throw_str("ptr." #name "(p, v)"); \
        *(ctype*)ptr_arg(a[0]) = (ctype)v_to_int(a[1]); \
        return v_null(); \
    }

PTR_SETTER(set_u8,  uint8_t)
PTR_SETTER(set_i8,  int8_t)
PTR_SETTER(set_u16, uint16_t)
PTR_SETTER(set_i16, int16_t)
PTR_SETTER(set_u32, uint32_t)
PTR_SETTER(set_i32, int32_t)
PTR_SETTER(set_u64, uint64_t)
PTR_SETTER(set_i64, int64_t)

static Value bi_ptr_set_f32(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2) lolli_throw_str("ptr.set_f32(p, v)");
    *(float*)ptr_arg(a[0]) = (float)v_to_double(a[1]);
    return v_null();
}
static Value bi_ptr_set_f64(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2) lolli_throw_str("ptr.set_f64(p, v)");
    *(double*)ptr_arg(a[0]) = v_to_double(a[1]);
    return v_null();
}
static Value bi_ptr_set_ptr(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2) lolli_throw_str("ptr.set_ptr(p, v)");
    *(void**)ptr_arg(a[0]) = ptr_arg(a[1]);
    return v_null();
}
static Value bi_ptr_set_str(Env *e, Value *a, int n) {
    (void)e;
    if (n != 2) lolli_throw_str("ptr.set_str(p, s)");
    char *dst = (char*)ptr_arg(a[0]);
    const char *src = (a[1].kind == V_STR) ? a[1].str->chars : NULL;
    if (!src) { dst[0] = 0; return v_null(); }
    size_t len = strlen(src);
    memcpy(dst, src, len + 1);
    return v_null();
}

/* ---------- Struct ---------- */

static int type_size_align(char c, size_t *sz, size_t *al) {
    switch (c) {
        case 'b': case 'B': case 'c': case '?': *sz=1; *al=1; return 0;
        case 'h': case 'H': *sz=2; *al=2; return 0;
        case 'i': case 'I': case 'f': *sz=4; *al=4; return 0;
        case 'l': case 'L': case 'd': case 'z': case 'Z': *sz=8; *al=8; return 0;
        case 'p': case '*': case 's': *sz=sizeof(void*); *al=sizeof(void*); return 0;
    }
    return -1;
}

static Value bi_ffi_struct(Env *e, Value *a, int n) {
    (void)e;
    if (n != 1 || a[0].kind != V_LIST) lolli_throw_str("ffi.struct([[name, type], ...])");
    int nf = a[0].list->len;
    if (nf > 64) lolli_throw_str("too many fields (max 64)");
    Value v = v_struct();
    ObjStruct *s = v.strct;
    s->nfields = nf;
    if (nf > 0) {
        s->names = calloc(nf, sizeof(char*));
        s->codes = calloc(nf, 1);
        s->offsets = calloc(nf, sizeof(size_t));
        if (!s->names || !s->codes || !s->offsets) lolli_throw_str("OOM");
    }
    size_t off = 0, max_align = 1;
    for (int i = 0; i < nf; i++) {
        Value f = a[0].list->items[i];
        if (f.kind != V_LIST || f.list->len != 2)
            lolli_throw_str("field must be [name, type]");
        Value name = f.list->items[0];
        Value ty = f.list->items[1];
        if (name.kind != V_STR || ty.kind != V_STR || ty.str->len < 1)
            lolli_throw_str("bad field");
        char c = ty.str->chars[0];
        size_t fs = 0, fa = 1;
        if (type_size_align(c, &fs, &fa) != 0) lolli_throw_str("unknown field type");
        off = (off + fa - 1) & ~(fa - 1);
        s->names[i] = strdup(name.str->chars);
        s->codes[i] = c;
        s->offsets[i] = off;
        off += fs;
        if (fa > max_align) max_align = fa;
    }
    off = (off + max_align - 1) & ~(max_align - 1);
    s->size = off;
    s->alignment = max_align;
    return v;
}

static int struct_find(ObjStruct *s, const char *name) {
    for (int i = 0; i < s->nfields; i++)
        if (!strcmp(s->names[i], name)) return i;
    return -1;
}

Value ffi_struct_method(Value self, const char *method, Value *args, int nargs) {
    ObjStruct *s = self.strct;

    if (!strcmp(method, "size"))  return v_int((long long)s->size);
    if (!strcmp(method, "align")) return v_int((long long)s->alignment);

    if (!strcmp(method, "fields")) {
        Value lst = v_list(); push_root(lst);
        for (int i = 0; i < s->nfields; i++) {
            Value sv = v_str(s->names[i]); push_root(sv);
            bi_push(NULL, (Value[]){lst, sv}, 2);
            pop_root();
        }
        pop_root(); return lst;
    }
    if (!strcmp(method, "offset")) {
        if (nargs != 1 || args[0].kind != V_STR) lolli_throw_str("offset(name)");
        int i = struct_find(s, args[0].str->chars);
        if (i < 0) lolli_throw_str("no such field");
        return v_int((long long)s->offsets[i]);
    }
    if (!strcmp(method, "new")) {
        void *p = calloc(1, s->size ? s->size : 1);
        if (!p) lolli_throw_str("OOM");
        return v_ptr((uintptr_t)p);
    }
    if (!strcmp(method, "free")) {
        if (nargs != 1 || args[0].kind != V_PTR) lolli_throw_str("free(p)");
        free((void*)args[0].ptr);
        return v_null();
    }
    if (!strcmp(method, "get")) {
        if (nargs != 2 || args[0].kind != V_PTR || args[1].kind != V_STR)
            lolli_throw_str("get(p, name)");
        int i = struct_find(s, args[1].str->chars);
        if (i < 0) lolli_throw_str("no such field");
        char *fp = (char*)args[0].ptr + s->offsets[i];
        return unpack_c_arg(fp, s->codes[i]);
    }
    if (!strcmp(method, "set")) {
        if (nargs != 3 || args[0].kind != V_PTR || args[1].kind != V_STR)
            lolli_throw_str("set(p, name, val)");
        int i = struct_find(s, args[1].str->chars);
        if (i < 0) lolli_throw_str("no such field");
        char *fp = (char*)args[0].ptr + s->offsets[i];
        Value val = args[2];
        switch (s->codes[i]) {
            case 'b': case 'c': *(int8_t*)fp   = (int8_t)v_to_int(val); break;
            case 'B': case '?': *(uint8_t*)fp  = (uint8_t)v_to_int(val); break;
            case 'h': *(int16_t*)fp  = (int16_t)v_to_int(val); break;
            case 'H': *(uint16_t*)fp = (uint16_t)v_to_int(val); break;
            case 'i': *(int32_t*)fp  = (int32_t)v_to_int(val); break;
            case 'I': *(uint32_t*)fp = (uint32_t)v_to_int(val); break;
            case 'l': *(int64_t*)fp  = (int64_t)v_to_int(val); break;
            case 'L': *(uint64_t*)fp = (uint64_t)v_to_int(val); break;
            case 'f': *(float*)fp    = (float)v_to_double(val); break;
            case 'd': *(double*)fp   = v_to_double(val); break;
            case 's': *(char**)fp    = (val.kind == V_STR) ? val.str->chars : NULL; break;
            case 'p': case '*': *(void**)fp = (val.kind == V_PTR) ? (void*)val.ptr : NULL; break;
            case 'z': *(uint64_t*)fp = (uint64_t)v_to_int(val); break;
            case 'Z': *(int64_t*)fp  = (int64_t)v_to_int(val); break;
        }
        return v_null();
    }
    lolli_throw_str("unknown struct method");
    return v_null();
}

/* ---------- Registration ---------- */
static ModuleEntry ffi_mod[] = {
    {"load",      1, bi_ffi_load},
    {"sym",       2, bi_ffi_sym},
    {"call",      4, bi_ffi_call},
    {"errno",     0, bi_ffi_errno},
    {"set_errno", 1, bi_ffi_set_errno},
    {"sizeof",    1, bi_ffi_sizeof},
    {"closure",   3, bi_ffi_closure},
    {"free",      1, bi_ffi_free},
    {"struct",    1, bi_ffi_struct},
    {"load_cxx",  1, bi_ffi_load_cxx},
    {"demangle",  1, bi_ffi_demangle},
};
static ModuleEntry ptr_mod[] = {
    {"alloc",     1, bi_ptr_alloc},
    {"free",      1, bi_ptr_free},
    {"realloc",   2, bi_ptr_realloc},
    {"add",       2, bi_ptr_add},
    {"diff",      2, bi_ptr_diff},
    {"is_null",   1, bi_ptr_is_null},
    {"copy",      3, bi_ptr_copy},
    {"memset",    3, bi_ptr_memset},
    {"memcmp",    3, bi_ptr_memcmp},
    {"get_u8",    1, bi_ptr_get_u8},
    {"get_i8",    1, bi_ptr_get_i8},
    {"get_u16",   1, bi_ptr_get_u16},
    {"get_i16",   1, bi_ptr_get_i16},
    {"get_u32",   1, bi_ptr_get_u32},
    {"get_i32",   1, bi_ptr_get_i32},
    {"get_u64",   1, bi_ptr_get_u64},
    {"get_i64",   1, bi_ptr_get_i64},
    {"get_f32",   1, bi_ptr_get_f32},
    {"get_f64",   1, bi_ptr_get_f64},
    {"get_ptr",   1, bi_ptr_get_ptr},
    {"get_str",   1, bi_ptr_get_str},
    {"get_bytes", 2, bi_ptr_get_bytes},
    {"set_u8",    2, bi_ptr_set_u8},
    {"set_i8",    2, bi_ptr_set_i8},
    {"set_u16",   2, bi_ptr_set_u16},
    {"set_i16",   2, bi_ptr_set_i16},
    {"set_u32",   2, bi_ptr_set_u32},
    {"set_i32",   2, bi_ptr_set_i32},
    {"set_u64",   2, bi_ptr_set_u64},
    {"set_i64",   2, bi_ptr_set_i64},
    {"set_f32",   2, bi_ptr_set_f32},
    {"set_f64",   2, bi_ptr_set_f64},
    {"set_ptr",   2, bi_ptr_set_ptr},
    {"set_str",   2, bi_ptr_set_str},
};

void ffi_register(Env *g) {
    env_define(g, "ffi", v_module("ffi", ffi_mod,
                (int)(sizeof(ffi_mod) / sizeof(ffi_mod[0]))));
    env_define(g, "ptr", v_module("ptr", ptr_mod,
                (int)(sizeof(ptr_mod) / sizeof(ptr_mod[0]))));
}