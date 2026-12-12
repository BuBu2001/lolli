#include "lolli.h"
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

/* ---------- Типы ---------- */
typedef enum {
    TY_UNKNOWN, TY_ANY, TY_NULL, TY_BOOL, TY_INT, TY_FLOAT,
    TY_STR, TY_LIST, TY_MAP, TY_FN, TY_BYTES, TY_PTR
} Type;

static const char *type_name(Type t) {
    switch (t) {
        case TY_UNKNOWN: return "unknown";
        case TY_ANY:     return "any";
        case TY_NULL:    return "null";
        case TY_BOOL:    return "bool";
        case TY_INT:     return "int";
        case TY_FLOAT:   return "float";
        case TY_STR:     return "str";
        case TY_LIST:    return "list";
        case TY_MAP:     return "map";
        case TY_FN:      return "fn";
        case TY_BYTES:   return "bytes";
        case TY_PTR:     return "ptr";
    }
    return "?";
}

static Type type_from_str(const char *s) {
    if (!s) return TY_UNKNOWN;
    if (!strcmp(s, "any"))   return TY_ANY;
    if (!strcmp(s, "null"))  return TY_NULL;
    if (!strcmp(s, "bool"))  return TY_BOOL;
    if (!strcmp(s, "int"))   return TY_INT;
    if (!strcmp(s, "float")) return TY_FLOAT;
    if (!strcmp(s, "str"))   return TY_STR;
    if (!strcmp(s, "list"))  return TY_LIST;
    if (!strcmp(s, "map"))   return TY_MAP;
    if (!strcmp(s, "fn"))    return TY_FN;
    if (!strcmp(s, "bytes")) return TY_BYTES;
    if (!strcmp(s, "ptr"))   return TY_PTR;
    return TY_UNKNOWN;
}

static int type_compatible(Type expected, Type got) {
    if (expected == TY_ANY || got == TY_ANY) return 1;
    if (expected == TY_UNKNOWN || got == TY_UNKNOWN) return 1;
    if (expected == got) return 1;
    if (expected == TY_FLOAT && got == TY_INT) return 1;  /* int → float */
    return 0;
}

static void type_error(int line, const char *fmt, ...) {
    fprintf(stderr, "lolli: type error at line %d: ", line);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    exit(1);
}

/* ---------- Env типов ---------- */
#define TENV_MAX 1024

typedef struct {
    const char *name;
    Type type;
    const char **param_types;   /* для функций: типы параметров */
    int nparams;
    const char *ret_type;       /* для функций: тип возврата */
} TEntry;

typedef struct {
    TEntry entries[TENV_MAX];
    int len;
} TypeEnv;

static TEntry *tenv_find(TypeEnv *e, const char *name) {
    for (int i = e->len - 1; i >= 0; i--)
        if (!strcmp(e->entries[i].name, name)) return &e->entries[i];
    return NULL;
}

static void tenv_push(TypeEnv *e, const char *name, Type t) {
    if (e->len >= TENV_MAX) { fprintf(stderr, "lolli: type env overflow\n"); exit(1); }
    e->entries[e->len].name = name;
    e->entries[e->len].type = t;
    e->entries[e->len].param_types = NULL;
    e->entries[e->len].nparams = 0;
    e->entries[e->len].ret_type = NULL;
    e->len++;
}

static TEntry *tenv_push_fn(TypeEnv *e, const char *name,
                            const char **param_types, int nparams,
                            const char *ret_type) {
    if (e->len >= TENV_MAX) { fprintf(stderr, "lolli: type env overflow\n"); exit(1); }
    TEntry *en = &e->entries[e->len++];
    en->name = name;
    en->type = TY_FN;
    en->param_types = param_types;
    en->nparams = nparams;
    en->ret_type = ret_type;
    return en;
}

/* ---------- Infer ---------- */
static Type infer(Node *n, TypeEnv *env);

static Type infer_bin(Node *n, TypeEnv *env) {
    if (n->op == T_DOTDOT) return TY_UNKNOWN;
    if (n->op == T_AND || n->op == T_OR) return TY_BOOL;
    Type l = infer(n->a, env);
    Type r = infer(n->b, env);
    switch (n->op) {
        case T_PLUS:
            if (l == TY_STR || r == TY_STR) return TY_STR;
            if (l == TY_FLOAT || r == TY_FLOAT) return TY_FLOAT;
            if (l == TY_INT && r == TY_INT) return TY_INT;
            return TY_UNKNOWN;
        case T_MINUS: case T_STAR: case T_SLASH:
            if (l == TY_FLOAT || r == TY_FLOAT) return TY_FLOAT;
            if (l == TY_INT && r == TY_INT) return TY_INT;
            return TY_UNKNOWN;
        case T_PCT: return TY_INT;
        case T_EQ: case T_NE: case T_LT: case T_LE: case T_GT: case T_GE:
            return TY_BOOL;
        default: return TY_UNKNOWN;
    }
}

static Type infer_call(Node *n, TypeEnv *env) {
    if (n->a->kind != N_IDENT) return TY_UNKNOWN;
    TEntry *fn = tenv_find(env, n->a->sval);
    if (!fn) return TY_UNKNOWN;
    if (fn->type != TY_FN) return TY_UNKNOWN;
    if (fn->nparams >= 0 && n->nitems != fn->nparams) {
        type_error(n->line, "call to '%s': expected %d args, got %d",
                   fn->name, fn->nparams, n->nitems);
    }
    for (int i = 0; i < n->nitems && i < fn->nparams; i++) {
        Type declared = type_from_str(fn->param_types[i]);
        if (declared == TY_UNKNOWN || declared == TY_ANY) continue;
        Type got = infer(n->items[i], env);
        if (!type_compatible(declared, got)) {
            type_error(n->line, "call to '%s' arg %d: expected %s, got %s",
                       fn->name, i + 1, type_name(declared), type_name(got));
        }
    }
    return type_from_str(fn->ret_type);
}

static Type infer(Node *n, TypeEnv *env) {
    if (!n) return TY_NULL;
    switch (n->kind) {
        case N_NULL:  return TY_NULL;
        case N_BOOL:  return TY_BOOL;
        case N_INT:   return TY_INT;
        case N_FLOAT: return TY_FLOAT;
        case N_STR:   return TY_STR;
        case N_IDENT: {
            TEntry *e = tenv_find(env, n->sval);
            if (!e) return TY_UNKNOWN;
            return e->type;
        }
        case N_LIST: return TY_LIST;
        case N_MAP:  return TY_MAP;
        case N_BIN:  return infer_bin(n, env);
        case N_UN:   return n->op == T_NOT ? TY_BOOL : infer(n->a, env);
        case N_CALL: return infer_call(n, env);
        case N_INDEX: case N_METHOD: return TY_UNKNOWN;
        case N_FN:    return TY_FN;
        default:      return TY_UNKNOWN;
    }
}

/* ---------- Check ---------- */
static void check_block(Node *block, TypeEnv *env);
static void check_stmt(Node *n, TypeEnv *env);

static void check_fn_body(Node *fn, TypeEnv *outer) {
    TypeEnv env = *outer;
    for (int i = 0; i < fn->nparams; i++) {
        Type t = fn->param_types ? type_from_str(fn->param_types[i]) : TY_UNKNOWN;
        tenv_push(&env, fn->params[i], t);
    }
    check_block(fn->a, &env);
}

static void check_return(Node *n, TypeEnv *env, const char *fn_name, const char *ret_type) {
    Type decl = type_from_str(ret_type);
    Type got = n->a ? infer(n->a, env) : TY_NULL;
    if (decl == TY_UNKNOWN || decl == TY_ANY) return;
    if (!type_compatible(decl, got)) {
        type_error(n->line, "return in '%s': expected %s, got %s",
                   fn_name, type_name(decl), type_name(got));
    }
}

/* Проходим по блоку, ловя return, чтобы сверить с ret_type */
static void check_block_with_ret(Node *block, TypeEnv *env,
                                  const char *fn_name, const char *ret_type) {
    for (int i = 0; i < block->nitems; i++) {
        Node *s = block->items[i];
        if (s->kind == N_RETURN) {
            check_return(s, env, fn_name, ret_type);
        } else {
            check_stmt(s, env);
        }
    }
}

static void check_let(Node *n, TypeEnv *env) {
    Type ann = type_from_str(n->type_ann);
    if (n->a && n->a->kind == N_FN) {
        Node *fn = n->a;
        TEntry *en = tenv_push_fn(env, n->sval, fn->param_types, fn->nparams, fn->ret_type);
        (void)en;
        check_fn_body(fn, env);
        return;
    }
    Type got = infer(n->a, env);
    if (ann != TY_UNKNOWN && ann != TY_ANY && !type_compatible(ann, got)) {
        type_error(n->line, "let '%s': expected %s, got %s",
                   n->sval, type_name(ann), type_name(got));
    }
    tenv_push(env, n->sval, ann != TY_UNKNOWN ? ann : got);
}

static void check_assign(Node *n, TypeEnv *env) {
    if (n->a->kind != N_IDENT) return;
    TEntry *e = tenv_find(env, n->a->sval);
    if (!e) return;
    if (e->type == TY_UNKNOWN || e->type == TY_ANY) return;
    Type got = infer(n->b, env);
    if (!type_compatible(e->type, got)) {
        type_error(n->line, "assign '%s': expected %s, got %s",
                   n->a->sval, type_name(e->type), type_name(got));
    }
}

static void check_stmt(Node *n, TypeEnv *env) {
    switch (n->kind) {
        case N_LET:    check_let(n, env); break;
        case N_ASSIGN: check_assign(n, env); break;
        case N_EXPR_STMT: (void)infer(n->a, env); break;
        case N_IF: {
            (void)infer(n->a, env);
            int mark = env->len;
            check_block(n->b, env);
            env->len = mark;
            if (n->c) {
                int mark2 = env->len;
                check_stmt(n->c, env);
                env->len = mark2;
            }
            break;
        }
        case N_WHILE: {
            (void)infer(n->a, env);
            int mark = env->len;
            check_block(n->b, env);
            env->len = mark;
            break;
        }
        case N_FOR: {
            int mark = env->len;
            /* for i in X: i — int, если X range */
            if (n->a->kind == N_BIN && n->a->op == T_DOTDOT) {
                tenv_push(env, n->sval, TY_INT);
            } else {
                tenv_push(env, n->sval, TY_UNKNOWN);
            }
            (void)infer(n->a, env);
            check_block(n->b, env);
            env->len = mark;
            break;
        }
        case N_RETURN: break;  /* проверяется в check_block_with_ret */
        case N_BLOCK: {
            int mark = env->len;
            check_block(n, env);
            env->len = mark;
            break;
        }
        case N_FN: break;      /* fn как expression (без let) — пропускаем */
        default: break;
    }
}

static void check_block(Node *block, TypeEnv *env) {
    for (int i = 0; i < block->nitems; i++) {
        check_stmt(block->items[i], env);
    }
}

void check_prog(Node *prog) {
    TypeEnv env = {0};
    /* Первый проход: собрать сигнатуры всех fn/let в env (рекурсия) */
    for (int i = 0; i < prog->nitems; i++) {
        Node *s = prog->items[i];
        if (s->kind == N_LET && s->a && s->a->kind == N_FN) {
            Node *fn = s->a;
            tenv_push_fn(&env, s->sval, fn->param_types, fn->nparams, fn->ret_type);
        } else if (s->kind == N_LET) {
            /* тип из аннотации; если нет — infer делать рано (зависимости). */
            Type ann = type_from_str(s->type_ann);
            tenv_push(&env, s->sval, ann);
        }
    }
    /* Второй проход: проверка тел */
    for (int i = 0; i < prog->nitems; i++) {
        Node *s = prog->items[i];
        if (s->kind == N_LET && s->a && s->a->kind == N_FN) {
            Node *fn = s->a;
            check_block_with_ret(fn->a, &env, s->sval, fn->ret_type);
        } else if (s->kind == N_LET) {
            Type got = infer(s->a, &env);
            Type ann = type_from_str(s->type_ann);
            if (ann != TY_UNKNOWN && ann != TY_ANY && !type_compatible(ann, got)) {
                type_error(s->line, "let '%s': expected %s, got %s",
                           s->sval, type_name(ann), type_name(got));
            }
        } else {
            check_stmt(s, &env);
        }
    }
}