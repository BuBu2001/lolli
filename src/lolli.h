#ifndef LOLLI_H
#define LOLLI_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>

typedef struct Chunk { struct Chunk *next; size_t used, cap; char data[]; } Chunk;
typedef struct Arena { Chunk *head; } Arena;
Arena *arena_new(void);
void  *arena_alloc(Arena *a, size_t n);
char  *arena_strndup(Arena *a, const char *s, size_t n);
char  *arena_strdup(Arena *a, const char *s);

typedef enum {
    T_EOF=0, T_INT, T_FLOAT, T_STR, T_IDENT,
    T_LET, T_FN, T_IF, T_ELSE, T_WHILE, T_FOR, T_IN, T_RETURN,
    T_TRUE, T_FALSE, T_NULL, T_BREAK, T_CONTINUE, T_USE, T_MATCH, T_IMPORT,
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

typedef enum {
    N_NULL, N_BOOL, N_INT, N_FLOAT, N_STR, N_IDENT,
    N_LIST, N_MAP, N_BIN, N_UN, N_CALL, N_INDEX, N_METHOD,
    N_LET, N_ASSIGN, N_IF, N_WHILE, N_FOR, N_FN, N_RETURN,
    N_BLOCK, N_EXPR_STMT, N_BREAK, N_CONTINUE, N_USE, N_MATCH, N_IMPORT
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
};

Node *lolli_parse(Arena *a, Token *toks, int ntok);

/* ---------- GC Objects ---------- */
typedef enum { OBJ_STRING, OBJ_LIST, OBJ_MAP, OBJ_FN, OBJ_FILE, OBJ_ENV, OBJ_RANGE, OBJ_MODULE, OBJ_BYTES } ObjType;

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
typedef struct ModuleEntry ModuleEntry;

typedef enum { V_NULL, V_BOOL, V_INT, V_FLOAT, V_STR, V_LIST, V_MAP, V_FN, V_NATIVE, V_FILE, V_RANGE, V_MODULE, V_BYTES } VK;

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
    };
};

typedef struct MapEntry {
    Value key;
    Value val;
} MapEntry;

struct ObjString { Obj obj; char *chars; int len; };
struct ObjList { Obj obj; Value *items; int len, cap; };
struct ObjMap { Obj obj; MapEntry *entries; int len, cap; };
struct ObjFn { Obj obj; const char *name; const char **params; int nparams; Node *body; Env *closure; };
struct ObjFile { Obj obj; FILE *fp; bool closed; };
struct ObjRange { Obj obj; long long start; long long end; };

// ЭТАП 3: бинарные данные
struct ObjBytes {
    Obj obj;
    unsigned char *data;
    int len, cap;
};

struct ModuleEntry {
    const char *name;
    int arity;
    Value (*fn)(Env *env, Value *args, int n);
};

struct ObjModule {
    Obj obj;
    const char *name;
    ModuleEntry *entries;
    int len;
};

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
const char *v_typename(Value v);
void v_print(FILE *f, Value v);
char *v_to_string(Value v);
bool v_truthy(Value v);
bool v_eq(Value a, Value b);
long long v_to_int(Value v);
double v_to_double(Value v);

Env  *env_new(Env *parent);
Value *env_find(Env *e, const char *name);
void  env_define(Env *e, const char *name, Value v);
void  env_assign(Env *e, const char *name, Value v);

int lolli_run_file(const char *path);
int lolli_run_source(const char *src, const char *name);

#endif