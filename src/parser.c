#include "lolli.h"
#include <string.h>
#include <stdlib.h>

typedef struct { Arena *a; Token *toks; int pos, n; } P;

static Node *parse_expr(P *p, int min_bp);
static Node *parse_stmt(P *p);
static Node *parse_block(P *p);
static Node *parse_primary(P *p);
static Node *parse_fn(P *p, int line);
static Node *parse_prefix(P *p);
static Node *parse_postfix(P *p, Node *n);

static Node *nnew(P *p, NodeKind k, int line) {
    Node *n = arena_alloc(p->a, sizeof(Node));
    memset(n, 0, sizeof(*n));
    n->kind = k; n->line = line;
    return n;
}

static Token *peek(P *p) { return &p->toks[p->pos]; }
static Token *advance(P *p) { return &p->toks[p->pos++]; }
static int check(P *p, TokKind k) { return p->toks[p->pos].kind == k; }
static int match(P *p, TokKind k) { if (check(p,k)) { p->pos++; return 1; } return 0; }

static void perr(P *p, const char *msg) {
    Token *t = peek(p);
    fprintf(stderr, "lolli: %s at %d:%d\n", msg, t->line, t->col);
    exit(1);
}
static Token *expect(P *p, TokKind k, const char *what) {
    if (!check(p, k)) perr(p, what);
    return advance(p);
}

/* ---------- Type annotations (14a) ---------- */
static int is_type_name(const char *s) {
    static const char *names[] = {
        "int", "float", "str", "bool", "null", "any",
        "list", "map", "fn", "bytes", "ptr", "window", "struct",
        NULL
    };
    for (int i = 0; names[i]; i++)
        if (!strcmp(s, names[i])) return 1;
    return 0;
}

static const char *parse_type(P *p) {
    Token *t = peek(p);
    /* null — это keyword T_NULL, а не T_IDENT */
    if (t->kind == T_NULL) {
        advance(p);
        return "null";
    }
    if (t->kind != T_IDENT) {
        perr(p, "expected type name");
    }
    const char *name = arena_strndup(p->a, t->start, t->len);
    if (!is_type_name(name)) {
        char buf[128];
        snprintf(buf, sizeof buf, "unknown type '%s'", name);
        perr(p, buf);
    }
    advance(p);
    return name;
}
static int infix_bp(TokKind k) {
    switch (k) {
        case T_OR: return 1;
        case T_AND: return 2;
        case T_EQ: case T_NE: return 3;
        case T_LT: case T_LE: case T_GT: case T_GE: return 4;
        case T_DOTDOT: return 5;
        case T_PLUS: case T_MINUS: return 6;
        case T_STAR: case T_SLASH: case T_PCT: return 7;
        default: return -1;
    }
}

static Node *parse_prefix(P *p) {
    Token *t = peek(p);
    int line = t->line;
    if (t->kind == T_MINUS || t->kind == T_NOT) {
        advance(p);
        Node *n = nnew(p, N_UN, line);
        n->op = t->kind;
        n->a = parse_expr(p, 8);
        return n;
    }
    return parse_primary(p);
}

static Node *parse_postfix(P *p, Node *n) {
    for (;;) {
        if (match(p, T_LP)) {
            Node *call = nnew(p, N_CALL, n->line);
            call->a = n;
            Node **args = NULL; int na = 0, ca = 0;
            if (!check(p, T_RP)) {
                for (;;) {
                    if (na == ca) { ca = ca ? ca*2 : 4; args = realloc(args, ca*sizeof(Node*)); }
                    args[na++] = parse_expr(p, 0);
                    if (!match(p, T_COMMA)) break;
                    if (check(p, T_RP)) break;  /* trailing comma */
                }
            }
            expect(p, T_RP, "expected ')' after arguments");
            call->items = args; call->nitems = na;
            n = call;
        } else if (match(p, T_LBK)) {
            Node *ix = nnew(p, N_INDEX, n->line);
            ix->a = n;
            ix->b = parse_expr(p, 0);
            expect(p, T_RBK, "expected ']'");
            n = ix;
        } else if (match(p, T_DOT)) {
            Token *method = expect(p, T_IDENT, "expected method name");
            Node *m = nnew(p, N_METHOD, n->line);
            m->a = n;
            m->sval = arena_strndup(p->a, method->start, method->len);

            expect(p, T_LP, "expected '(' after method name");
            Node **args = NULL; int na = 0, ca = 0;
            if (!check(p, T_RP)) {
                for (;;) {
                    if (na == ca) { ca = ca ? ca*2 : 4; args = realloc(args, ca*sizeof(Node*)); }
                    args[na++] = parse_expr(p, 0);
                    if (!match(p, T_COMMA)) break;
                    if (check(p, T_RP)) break;  /* trailing comma */
                }
            }
            expect(p, T_RP, "expected ')'");
            m->items = args; m->nitems = na;
            n = m;
        } else break;
    }
    return n;
}

static Node *parse_primary(P *p) {
    Token *t = peek(p);
    int line = t->line;
    switch (t->kind) {
        case T_INT: { advance(p); Node *n = nnew(p, N_INT, line); n->ival = t->ival; return n; }
        case T_FLOAT: { advance(p); Node *n = nnew(p, N_FLOAT, line); n->fval = t->fval; return n; }
        case T_STR: { advance(p); Node *n = nnew(p, N_STR, line); n->sval = t->start; return n; }
        case T_TRUE: { advance(p); Node *n = nnew(p, N_BOOL, line); n->ival = 1; return n; }
        case T_FALSE: { advance(p); Node *n = nnew(p, N_BOOL, line); n->ival = 0; return n; }
        case T_NULL: { advance(p); return nnew(p, N_NULL, line); }
        case T_IDENT: {
            advance(p);
            Node *n = nnew(p, N_IDENT, line);
            n->sval = arena_strndup(p->a, t->start, t->len);
            return n;
        }
        default: break;
    }
    if (match(p, T_LP)) {
        Node *e = parse_expr(p, 0);
        expect(p, T_RP, "expected ')'");
        return e;
    }
    if (match(p, T_LBK)) {
        Node *n = nnew(p, N_LIST, line);
        Node **items = NULL; int ni = 0, ci = 0;
        if (!check(p, T_RBK)) {
            for (;;) {
                if (ni == ci) { ci = ci ? ci*2 : 4; items = realloc(items, ci*sizeof(Node*)); }
                items[ni++] = parse_expr(p, 0);
                if (!match(p, T_COMMA)) break;
                if (check(p, T_RBK)) break;  /* trailing comma */
            }
        }
        expect(p, T_RBK, "expected ']'");
        n->items = items; n->nitems = ni;
        return n;
    }
    if (match(p, T_LB)) {
        Node *n = nnew(p, N_MAP, line);
        Node **keys = NULL, **vals = NULL; int nk = 0, ck = 0;
        if (!check(p, T_RB)) {
            for (;;) {
                if (nk == ck) {
                    ck = ck ? ck*2 : 4;
                    keys = realloc(keys, ck*sizeof(Node*));
                    vals = realloc(vals, ck*sizeof(Node*));
                }
                keys[nk] = parse_expr(p, 0);
                expect(p, T_COLON, "expected ':' in map");
                vals[nk] = parse_expr(p, 0);
                nk++;
                if (!match(p, T_COMMA)) break;
                if (check(p, T_RB)) break;  /* trailing comma */
            }
        }
        expect(p, T_RB, "expected '}' in map");
        n->items = keys; n->vals = vals; n->nitems = nk;
        return n;
    }
    if (match(p, T_FN)) return parse_fn(p, line);
    perr(p, "expected expression");
    return NULL;
}

static Node *parse_fn(P *p, int line) {
    Node *n = nnew(p, N_FN, line);
    if (check(p, T_IDENT)) {
        Token *nt = advance(p);
        n->sval = arena_strndup(p->a, nt->start, nt->len);
    }
    expect(p, T_LP, "expected '(' after 'fn'");
    const char **params = NULL;
    const char **param_types = NULL;
    int np = 0, cp = 0;
    if (!check(p, T_RP)) {
        for (;;) {
            Token *pt = expect(p, T_IDENT, "expected parameter name");
            if (np == cp) {
                cp = cp ? cp * 2 : 4;
                params      = realloc(params,      cp * sizeof(char*));
                param_types = realloc(param_types, cp * sizeof(char*));
            }
            params[np] = arena_strndup(p->a, pt->start, pt->len);
            param_types[np] = NULL;
            if (match(p, T_COLON)) {
                param_types[np] = parse_type(p);
            }
            np++;
            if (!match(p, T_COMMA)) break;
            if (check(p, T_RP)) break;
        }
    }
    expect(p, T_RP, "expected ')'");
    n->params = params;
    n->param_types = param_types;
    n->nparams = np;
    if (match(p, T_ARROW)) {
        n->ret_type = parse_type(p);
    }
    n->a = parse_block(p);
    return n;
}

static Node *parse_expr(P *p, int min_bp) {
    Node *lhs = parse_prefix(p);
    lhs = parse_postfix(p, lhs);
    for (;;) {
        TokKind k = peek(p)->kind;
        int bp = infix_bp(k);
        if (bp < 0 || bp < min_bp) break;
        Token *op = advance(p);
        Node *rhs = parse_expr(p, bp + 1);
        Node *n = nnew(p, N_BIN, op->line);
        n->op = k; n->a = lhs; n->b = rhs;
        lhs = n;
    }
    return lhs;
}

static Node *parse_block(P *p) {
    Token *t = expect(p, T_LB, "expected '{'");
    Node *n = nnew(p, N_BLOCK, t->line);
    Node **stmts = NULL; int ns = 0, cs = 0;
    while (!check(p, T_RB) && !check(p, T_EOF)) {
        if (ns == cs) { cs = cs ? cs*2 : 8; stmts = realloc(stmts, cs*sizeof(Node*)); }
        stmts[ns++] = parse_stmt(p);
    }
    expect(p, T_RB, "expected '}'");
    n->items = stmts; n->nitems = ns;
    return n;
}

static Node *parse_stmt(P *p) {
    Token *t = peek(p);
    int line = t->line;
    switch (t->kind) {
        case T_TRY: {
            advance(p);
            Node *n = nnew(p, N_TRY, line);
            n->a = parse_block(p);
            expect(p, T_CATCH, "expected 'catch' after try block");
            Token *name = expect(p, T_IDENT, "expected error variable name");
            n->sval = arena_strndup(p->a, name->start, name->len);
            n->b = parse_block(p);
            return n;
        }
        case T_THROW: {
            advance(p);
            Node *n = nnew(p, N_THROW, line);
            n->a = parse_expr(p, 0);
            match(p, T_SEMI);
            return n;
        }
        case T_IMPORT: {
            advance(p);
            Token *path = expect(p, T_STR, "expected file path after 'import'");
            Node *n = nnew(p, N_IMPORT, line);
            n->sval = path->start;
            match(p, T_SEMI);
            return n;
        }
        case T_LET: {
            advance(p);
            Token *name = expect(p, T_IDENT, "expected name after 'let'");
            Node *n = nnew(p, N_LET, line);
            n->sval = arena_strndup(p->a, name->start, name->len);
            if (match(p, T_COLON)) {
                n->type_ann = parse_type(p);
            }
            expect(p, T_ASSIGN, "expected '=' in let");
            n->a = parse_expr(p, 0);
            match(p, T_SEMI);
            return n;
        }
        case T_IF: {
            advance(p);
            Node *n = nnew(p, N_IF, line);
            n->a = parse_expr(p, 0);
            n->b = parse_block(p);
            if (match(p, T_ELSE)) {
                if (check(p, T_IF)) n->c = parse_stmt(p);
                else n->c = parse_block(p);
            }
            return n;
        }
        case T_WHILE: {
            advance(p);
            Node *n = nnew(p, N_WHILE, line);
            n->a = parse_expr(p, 0);
            n->b = parse_block(p);
            return n;
        }
        case T_FOR: {
            advance(p);
            Token *name = expect(p, T_IDENT, "expected name after 'for'");
            expect(p, T_IN, "expected 'in'");
            Node *n = nnew(p, N_FOR, line);
            n->sval = arena_strndup(p->a, name->start, name->len);
            n->a = parse_expr(p, 0);
            n->b = parse_block(p);
            return n;
        }
        case T_MATCH: {
            advance(p);
            Node *n = nnew(p, N_MATCH, line);
            n->a = parse_expr(p, 0);
            expect(p, T_LB, "expected '{' in match");
            Node **cases = NULL; Node **blocks = NULL; int nc = 0, cc = 0;
            while (!check(p, T_RB) && !check(p, T_EOF)) {
                if (nc == cc) {
                    cc = cc ? cc*2 : 4;
                    cases = realloc(cases, cc*sizeof(Node*));
                    blocks = realloc(blocks, cc*sizeof(Node*));
                }
                if (check(p, T_IDENT) && peek(p)->len == 1 && peek(p)->start[0] == '_') {
                    advance(p);
                    cases[nc] = NULL;
                } else {
                    cases[nc] = parse_expr(p, 0);
                }
                expect(p, T_ARROW, "expected '=>' in match case");
                blocks[nc] = parse_block(p);
                nc++;
                match(p, T_COMMA);
            }
            expect(p, T_RB, "expected '}' in match");
            n->items = cases; n->vals = blocks; n->nitems = nc;
            return n;
        }
        case T_FN: {
            advance(p);
            Node *fn = parse_fn(p, line);
            if (fn->sval) {
                Node *let = nnew(p, N_LET, line);
                let->sval = fn->sval;
                let->a = fn;
                return let;
            }
            Node *es = nnew(p, N_EXPR_STMT, line);
            es->a = fn;
            match(p, T_SEMI);
            return es;
        }
        case T_RETURN: {
            advance(p);
            Node *n = nnew(p, N_RETURN, line);
            if (!check(p, T_SEMI) && !check(p, T_RB) && !check(p, T_EOF))
                n->a = parse_expr(p, 0);
            match(p, T_SEMI);
            return n;
        }
        case T_BREAK:    { advance(p); match(p, T_SEMI); return nnew(p, N_BREAK, line); }
        case T_CONTINUE: { advance(p); match(p, T_SEMI); return nnew(p, N_CONTINUE, line); }
        case T_USE: {
            advance(p);
            Token *name = expect(p, T_IDENT, "expected name after 'use'");
            expect(p, T_ASSIGN, "expected '=' in use");
            Node *n = nnew(p, N_USE, line);
            n->sval = arena_strndup(p->a, name->start, name->len);
            n->a = parse_expr(p, 0);
            n->b = parse_block(p);
            return n;
        }
        case T_LB: return parse_block(p);
        default: break;
    }
    Node *e = parse_expr(p, 0);
    if (match(p, T_ASSIGN)) {
        if (e->kind != N_IDENT && e->kind != N_INDEX) perr(p, "invalid assignment target");
        Node *n = nnew(p, N_ASSIGN, line);
        n->a = e;
        n->b = parse_expr(p, 0);
        match(p, T_SEMI);
        return n;
    }
    match(p, T_SEMI);
    Node *n = nnew(p, N_EXPR_STMT, line);
    n->a = e;
    return n;
}

Node *lolli_parse(Arena *a, Token *toks, int ntok) {
    P p = { .a = a, .toks = toks, .pos = 0, .n = ntok };
    Node *prog = nnew(&p, N_BLOCK, 1);
    Node **stmts = NULL; int ns = 0, cs = 0;
    while (!check(&p, T_EOF)) {
        if (ns == cs) { cs = cs ? cs*2 : 8; stmts = realloc(stmts, cs*sizeof(Node*)); }
        stmts[ns++] = parse_stmt(&p);
    }
    prog->items = stmts; prog->nitems = ns;
    return prog;
}