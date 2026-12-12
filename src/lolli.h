#ifndef LOLLI_H
#define LOLLI_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <pthread.h>
#include <setjmp.h>
#include <dlfcn.h>


/* ---------- Arena ---------- */
typedef struct ArenaChunk { struct ArenaChunk *next; size_t used, cap; char data[]; } ArenaChunk;
typedef struct Arena { ArenaChunk *head; } Arena;
/* forward declaration: Chunk = байткод, определяется ниже */
typedef struct ObjChunk Chunk;
typedef struct ObjChunk ObjChunk;
Arena *arena_new(void);
void  *arena_alloc(Arena *a, size_t n);
char  *arena_strndup(Arena *a, const char *s, size_t n);
char  *arena_strdup(Arena *a, const char *s);

/* ---------- Tokens ---------- */
typedef enum {
    T_EOF=0, T_INT, T_FLOAT, T_STR, T_IDENT,
    T_LET, T_FN, T_IF, T_ELSE, T_WHILE, T_FOR, T_IN, T_RETURN,
    T_TRUE, T_FALSE, T_NULL, T_BREAK, T_CONTINUE, T_USE, T_MATCH, T_IMPORT,
    T_TRY, T_CATCH, T_THROW,
    T_AND, T_OR, T_NOT,
    T_LP, T_RP, T_LB, T_RB, T_LBK, T_RBK,
    T_COMMA, T_SEMI, T_COLON, T_DOT, T_DOTDOT, T_ARROW,
    T_PLUS, T_MINUS, T_STAR, T_SLASH, T_PCT,
    T_ASSIGN, T_EQ, T_NE, T_LT, T_LE, T_GT, T_GE,
    T_BAD
} TokKind;

typedef struct {
    TokKind kind;
    const char *start;
    int len;
    int line, col;
    long long ival;
    double fval;
} Token;

typedef struct { Arena *arena; Token *toks; int ntok; } LexResult;
LexResult lolli_lex(Arena *a, const char *src);

/* ---------- AST ---------- */
typedef enum {
    N_NULL, N_BOOL, N_INT, N_FLOAT, N_STR, N_IDENT,
    N_LIST, N_MAP, N_BIN, N_UN, N_CALL, N_INDEX, N_METHOD,
    N_LET, N_ASSIGN, N_IF, N_WHILE, N_FOR, N_FN, N_RETURN,
    N_BLOCK, N_EXPR_STMT, N_BREAK, N_CONTINUE, N_USE, N_MATCH, N_IMPORT,
    N_TRY, N_THROW
} NodeKind;

typedef struct Node Node;
struct Node {
    NodeKind kind;
    int line;
    Node *a, *b, *c, *d;
    Node **items; int nitems;
    Node **vals;
    const char **params; int nparams;
    const char *sval;
    long long ival;
    double fval;
    TokKind op;
    /* Типы (14a): парсятся, но не проверяются */
    const char *type_ann;        /* тип переменной: "int", "str", ... или NULL */
    const char **param_types;    /* типы параметров fn (по одному на param) */
    const char *ret_type;        /* тип возврата fn: "int", "null", ... или NULL */
};

Node *lolli_parse(Arena *a, Token *toks, int ntok);

/* ---------- GC Objects ---------- */
typedef enum {
    OBJ_STRING, OBJ_LIST, OBJ_MAP, OBJ_FN, OBJ_FILE, OBJ_ENV,
    OBJ_RANGE, OBJ_MODULE, OBJ_BYTES, OBJ_THREAD, OBJ_WINDOW, OBJ_STRUCT, OBJ_CHUNK
} ObjType;

typedef struct Obj {
    struct Obj *next;
    uint8_t type;
    bool marked;
} Obj;

typedef struct Value Value;
typedef struct Env Env;
typedef struct Native Native;
typedef struct ObjString ObjString;
typedef struct ObjList ObjList;
typedef struct ObjMap ObjMap;
typedef struct ObjFn ObjFn;
typedef struct ObjFile ObjFile;
typedef struct ObjRange ObjRange;
typedef struct ObjModule ObjModule;
typedef struct ObjBytes ObjBytes;
typedef struct ObjThread ObjThread;
typedef struct ObjWindow ObjWindow;
typedef struct ObjStruct ObjStruct;
typedef struct ModuleEntry ModuleEntry;

typedef enum {
    V_NULL, V_BOOL, V_INT, V_FLOAT, V_STR, V_LIST, V_MAP, V_FN, V_NATIVE,
    V_FILE, V_RANGE, V_MODULE, V_BYTES, V_THREAD, V_WINDOW, V_PTR, V_STRUCT
} VK;

struct Value {
    VK kind;
    union {
        bool b;
        long long i;
        double f;
        ObjString *str;
        ObjList *list;
        ObjMap *map;
        ObjFn *fn;
        Native *native;
        ObjFile *file;
        ObjRange *range;
        ObjModule *module;
        ObjBytes *bytes;
        ObjThread *thread;
        ObjWindow *window;
        uintptr_t ptr;
        ObjStruct *strct;
    };
};

typedef struct MapEntry { Value key; Value val; } MapEntry;

struct ObjString { Obj obj; char *chars; int len; };
struct ObjList   { Obj obj; Value *items; int len, cap; };
struct ObjMap    { Obj obj; MapEntry *entries; int len, cap; };
struct ObjFn     { Obj obj; const char *name; const char **params; int nparams; Node *body; Chunk *code; Env *closure; };
struct ObjFile   { Obj obj; FILE *fp; bool closed; };
struct ObjRange  { Obj obj; long long start; long long end; };

struct ObjThread {
    Obj obj;
    pthread_t handle;
    bool joined, started;
    Value fn;
    Value *args;
    int nargs;
    Value result;
};

struct ObjBytes { Obj obj; unsigned char *data; int len, cap; };

/* X11 window: dpy = Display*, gc = GC, win = Window, wmDelete = Atom. */
struct ObjWindow {
    Obj obj;
    void *dpy;
    unsigned long win;
    unsigned long backbuf;
    void *gc;
    void *fontset;
    void *xft_draw;
    void *xft_font;
    void *xft_colors;
    int ncolors, capcolors;
    unsigned long wmDelete;
    int width, height;
    bool closed;
};

struct ObjStruct {
    Obj obj;
    int nfields;
    char **names;
    char *codes;
    size_t *offsets;
    size_t size;
    size_t alignment;
};

struct ModuleEntry {
    const char *name;
    int arity;
    Value (*fn)(Env *env, Value *args, int n);
};

struct ObjModule { Obj obj; const char *name; ModuleEntry *entries; int len; };

struct Env {
    Obj obj;
    Env *parent;
    const char **names;
    Value *vals;
    int len, cap;
};

struct Native {
    const char *name;
    int arity;
    Value (*fn)(Env *env, Value *args, int n);
};

typedef struct {
    Obj *objects;
    Env *global_env;
    Env *current_env;
    size_t num_objects;
    size_t max_objects;
    Value *globals;
    int nglobals;
    int capglobals;
} VM;

Value v_null(void);
Value v_bool(bool b);
Value v_int(long long i);
Value v_float(double f);
Value v_str(const char *s);
Value v_strn(const char *s, int n);
Value v_list(void);
Value v_map(void);
Value v_file(FILE *fp);
Value v_range(long long start, long long end);
Value v_module(const char *name, ModuleEntry *entries, int len);
Value v_bytes(unsigned char *data, int len);
Value v_bytes_empty(void);
Value v_ptr(uintptr_t addr);
const char *v_typename(Value v);
void v_print(FILE *f, Value v);
char *v_to_string(Value v);
bool v_truthy(Value v);
bool v_eq(Value a, Value b);
long long v_to_int(Value v);
double v_to_double(Value v);

void lolli_throw(Value err);
void lolli_throw_str(const char *msg);

Env  *env_new(Env *parent);
Value *env_find(Env *e, const char *name);
void  env_define(Env *e, const char *name, Value v);
void  env_assign(Env *e, const char *name, Value v);

void ffi_register(Env *g);
void gil_lock(void);
void gil_unlock(void);

int lolli_run_file(const char *path);
int lolli_run_source(const char *src, const char *name);

/* FFI hooks */
Value lolli_invoke(Value f, Value *args, int nargs);
void  lolli_gc_mark_value(Value v);
void  ffi_mark_closures(void);
void ffi_register(Env *g);
void gil_lock(void);
void gil_unlock(void);

Value v_struct(void);
Value ffi_struct_method(Value self, const char *method, Value *args, int nargs);

/* Runtime internals shared with ffi.c */
void  *gc_alloc(size_t size, ObjType type);
void   push_root(Value v);
void   pop_root(void);
Value  bi_push(Env *e, Value *a, int n);
/* ---------- Bytecode VM ---------- */
typedef enum {
    OP_CONST, OP_NULL, OP_TRUE, OP_FALSE,
    OP_POP,
    OP_GET_GLOBAL, OP_SET_GLOBAL, OP_DEFINE_GLOBAL,
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
    OP_NEG, OP_NOT,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE,
    OP_JUMP, OP_JUMP_IF_FALSE, OP_JUMP_IF_TRUE, OP_LOOP,
    OP_LIST, OP_MAP, OP_INDEX, OP_RANGE,
    OP_CALL, OP_METHOD,
    OP_FN,
    OP_GET_GS, OP_SET_GS, OP_DEF_GS,
    OP_DEF_GS_AND_ENV, OP_SET_GS_AND_ENV,
    OP_RETURN, OP_HALT,
} OpCode;

struct ObjChunk {
    Obj obj;
    uint8_t *code;
    int count, cap;
    Value *constants;
    int nconst, capconst;
    int *lines;
    int nlines, caplines;
    const char **names;
    int nnames, capnames;
};

Chunk *chunk_new(void);
int    chunk_const(Chunk *c, Value v);
int    chunk_name(Chunk *c, const char *name);
void   chunk_emit(Chunk *c, uint8_t byte, int line);
Value  chunk_get_const(Chunk *c, int idx);
const char *chunk_get_name(Chunk *c, int idx);
uint8_t chunk_at(Chunk *c, int ip);
int    chunk_size(Chunk *c);
void   chunk_patch_u16(Chunk *c, int pos, int value);

Chunk *compile_prog(Node *prog, int *ok, int *n_globals);
Chunk *compile_fn_body(Node *body, const char **params, int nparams, int *ok);
Value call_value(Value f, Value *args, int nargs);
Value vm_run(Chunk *c, Env *env, Value *globals);
Value call_builtin_method(Value obj, const char *method, Value *args, int nargs);
void  map_set_export(ObjMap *m, Value key, Value val);
Value map_get_export(Value m, Value key);
extern Obj *t_current_chunk_get(void);
extern void  t_current_chunk_set(Obj *c);
/* ---------- Static checker (14b) ---------- */
void check_prog(Node *prog);

#endif