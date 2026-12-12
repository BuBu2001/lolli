#include "lolli.h"
#include <string.h>
#include <stdlib.h>

typedef struct LoopCtx {
    int *breaks;
    int nbreaks, capbreaks;
    int *continues;
    int ncontinues, capcontinues;
    int continue_target;
    struct LoopCtx *prev;
} LoopCtx;

typedef struct {
    Chunk *chunk;
    int ok;
    LoopCtx *loop;
    const char **slots;
    int nslots, capslots;
    int is_function;
} C;

static int slot_find(C *c, const char *name) {
    for (int i = 0; i < c->nslots; i++)
        if (!strcmp(c->slots[i], name)) return i;
    return -1;
}

static int slot_add(C *c, const char *name) {
    int existing = slot_find(c, name);
    if (existing >= 0) return existing;
    if (c->nslots == c->capslots) {
        c->capslots = c->capslots ? c->capslots * 2 : 16;
        c->slots = realloc(c->slots, c->capslots * sizeof(char*));
    }
    c->slots[c->nslots] = strdup(name);
    return c->nslots++;
}

static void emit(C *c, uint8_t b, int line) { chunk_emit(c->chunk, b, line); }
static void emit_u16(C *c, int v, int line) {
    chunk_emit(c->chunk, (uint8_t)(v & 0xFF), line);
    chunk_emit(c->chunk, (uint8_t)((v >> 8) & 0xFF), line);
}

static void lc_add(LoopCtx *lc, int pos, int is_break) {
    int **arr = is_break ? &lc->breaks : &lc->continues;
    int *n    = is_break ? &lc->nbreaks : &lc->ncontinues;
    int *cap  = is_break ? &lc->capbreaks : &lc->capcontinues;
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 8;
        *arr = realloc(*arr, *cap * sizeof(int));
    }
    (*arr)[(*n)++] = pos;
}

static int is_unsupported_node(NodeKind k) {
    switch (k) {
        case N_TRY: case N_THROW: case N_MATCH: case N_IMPORT: case N_USE:
            return 1;
        default: return 0;
    }
}

static int scan_unsupported(Node *n) {
    if (!n) return 0;
    if (is_unsupported_node(n->kind)) return 1;
    if (scan_unsupported(n->a)) return 1;
    if (scan_unsupported(n->b)) return 1;
    if (scan_unsupported(n->c)) return 1;
    if (scan_unsupported(n->d)) return 1;
    for (int i = 0; i < n->nitems; i++) if (scan_unsupported(n->items[i])) return 1;
    if (n->vals) for (int i = 0; i < n->nitems; i++) if (scan_unsupported(n->vals[i])) return 1;
    return 0;
}

static void cexpr(C *c, Node *n);
static void cstmt(C *c, Node *n);
static void cblock(C *c, Node *block);

static void cexpr(C *c, Node *n) {
    switch (n->kind) {
        case N_NULL:  emit(c, OP_NULL, n->line); break;
        case N_BOOL:  emit(c, n->ival ? OP_TRUE : OP_FALSE, n->line); break;
        case N_INT: {
            int idx = chunk_const(c->chunk, v_int(n->ival));
            emit(c, OP_CONST, n->line); emit_u16(c, idx, n->line); break;
        }
        case N_FLOAT: {
            int idx = chunk_const(c->chunk, v_float(n->fval));
            emit(c, OP_CONST, n->line); emit_u16(c, idx, n->line); break;
        }
        case N_STR: {
            int idx = chunk_const(c->chunk, v_str(n->sval));
            emit(c, OP_CONST, n->line); emit_u16(c, idx, n->line); break;
        }
        case N_IDENT: {
            int slot = -1;
            if (!c->is_function) slot = slot_find(c, n->sval);
            if (slot >= 0) {
                emit(c, OP_GET_GS, n->line); emit_u16(c, slot, n->line);
            } else {
                int idx = chunk_name(c->chunk, n->sval);
                emit(c, OP_GET_GLOBAL, n->line); emit_u16(c, idx, n->line);
            }
            break;
        }
        case N_LIST: {
            for (int i = 0; i < n->nitems; i++) cexpr(c, n->items[i]);
            emit(c, OP_LIST, n->line); emit_u16(c, n->nitems, n->line); break;
        }
        case N_MAP: {
            for (int i = 0; i < n->nitems; i++) {
                cexpr(c, n->items[i]);
                cexpr(c, n->vals[i]);
            }
            emit(c, OP_MAP, n->line); emit_u16(c, n->nitems, n->line); break;
        }
        case N_INDEX: {
            cexpr(c, n->a);
            cexpr(c, n->b);
            emit(c, OP_INDEX, n->line); break;
        }
        case N_CALL: {
            cexpr(c, n->a);
            for (int i = 0; i < n->nitems; i++) cexpr(c, n->items[i]);
            emit(c, OP_CALL, n->line);
            emit(c, (uint8_t)n->nitems, n->line); break;
        }
        case N_METHOD: {
            cexpr(c, n->a);
            for (int i = 0; i < n->nitems; i++) cexpr(c, n->items[i]);
            int name_idx = chunk_name(c->chunk, n->sval);
            emit(c, OP_METHOD, n->line);
            emit(c, (uint8_t)n->nitems, n->line);
            emit_u16(c, name_idx, n->line); break;
        }
        case N_BIN: {
            if (n->op == T_DOTDOT) {
                cexpr(c, n->a);
                cexpr(c, n->b);
                emit(c, OP_RANGE, n->line); break;
            }
            if (n->op == T_AND) {
                cexpr(c, n->a);
                emit(c, OP_JUMP_IF_FALSE, n->line);
                int j = chunk_size(c->chunk); emit_u16(c, 0, n->line);
                emit(c, OP_POP, n->line);
                cexpr(c, n->b);
                chunk_patch_u16(c->chunk, j, chunk_size(c->chunk)); break;
            }
            if (n->op == T_OR) {
                cexpr(c, n->a);
                emit(c, OP_JUMP_IF_TRUE, n->line);
                int j = chunk_size(c->chunk); emit_u16(c, 0, n->line);
                emit(c, OP_POP, n->line);
                cexpr(c, n->b);
                chunk_patch_u16(c->chunk, j, chunk_size(c->chunk)); break;
            }
            cexpr(c, n->a);
            cexpr(c, n->b);
            switch (n->op) {
                case T_PLUS:  emit(c, OP_ADD, n->line); break;
                case T_MINUS: emit(c, OP_SUB, n->line); break;
                case T_STAR:  emit(c, OP_MUL, n->line); break;
                case T_SLASH: emit(c, OP_DIV, n->line); break;
                case T_PCT:   emit(c, OP_MOD, n->line); break;
                case T_EQ:    emit(c, OP_EQ,  n->line); break;
                case T_NE:    emit(c, OP_NE,  n->line); break;
                case T_LT:    emit(c, OP_LT,  n->line); break;
                case T_LE:    emit(c, OP_LE,  n->line); break;
                case T_GT:    emit(c, OP_GT,  n->line); break;
                case T_GE:    emit(c, OP_GE,  n->line); break;
                default: c->ok = 0; break;
            }
            break;
        }
        case N_UN: {
            cexpr(c, n->a);
            if (n->op == T_NOT)        emit(c, OP_NOT, n->line);
            else if (n->op == T_MINUS) emit(c, OP_NEG, n->line);
            else c->ok = 0;
            break;
        }
        case N_FN: {
            int ok_body = 0;
            Chunk *body_code = compile_fn_body(n->a, n->params, n->nparams, &ok_body);
            if (!ok_body) { c->ok = 0; break; }
            ObjFn *f = gc_alloc(sizeof(ObjFn), OBJ_FN);
            f->name = n->sval;
            f->params = n->params;
            f->nparams = n->nparams;
            f->body = n->a;
            f->code = body_code;
            f->closure = NULL;
            Value fv = {0}; fv.kind = V_FN; fv.fn = f;
            int idx = chunk_const(c->chunk, fv);
            emit(c, OP_FN, n->line); emit_u16(c, idx, n->line); break;
        }
        default: c->ok = 0; break;
    }
}

static void cstmt(C *c, Node *n) {
    switch (n->kind) {
        case N_LET: {
            cexpr(c, n->a);
            if (!c->is_function) {
                int slot = slot_add(c, n->sval);
                int nidx = chunk_name(c->chunk, n->sval);
                emit(c, OP_DEF_GS_AND_ENV, n->line);
                emit_u16(c, slot, n->line);
                emit_u16(c, nidx, n->line);
            } else {
                int idx = chunk_name(c->chunk, n->sval);
                emit(c, OP_DEFINE_GLOBAL, n->line); emit_u16(c, idx, n->line);
            }
            break;
        }
        case N_ASSIGN: {
            if (n->a->kind != N_IDENT) { c->ok = 0; break; }
            cexpr(c, n->b);
            int slot = -1;
            if (!c->is_function) slot = slot_find(c, n->a->sval);
            if (slot >= 0) {
                int nidx = chunk_name(c->chunk, n->a->sval);
                emit(c, OP_SET_GS_AND_ENV, n->line);
                emit_u16(c, slot, n->line);
                emit_u16(c, nidx, n->line);
            } else {
                int idx = chunk_name(c->chunk, n->a->sval);
                emit(c, OP_SET_GLOBAL, n->line); emit_u16(c, idx, n->line);
            }
            emit(c, OP_POP, n->line); break;
        }
        case N_EXPR_STMT: {
            cexpr(c, n->a);
            emit(c, OP_POP, n->line); break;
        }
        case N_IF: {
            cexpr(c, n->a);
            emit(c, OP_JUMP_IF_FALSE, n->line);
            int j1 = chunk_size(c->chunk); emit_u16(c, 0, n->line);
            emit(c, OP_POP, n->line);
            cstmt(c, n->b);
            emit(c, OP_JUMP, n->line);
            int j2 = chunk_size(c->chunk); emit_u16(c, 0, n->line);
            chunk_patch_u16(c->chunk, j1, chunk_size(c->chunk));
            emit(c, OP_POP, n->line);
            if (n->c) cstmt(c, n->c);
            chunk_patch_u16(c->chunk, j2, chunk_size(c->chunk)); break;
        }
        case N_WHILE: {
            LoopCtx lc = {0}; lc.prev = c->loop;
            int start = chunk_size(c->chunk);
            cexpr(c, n->a);
            emit(c, OP_JUMP_IF_FALSE, n->line);
            int jend = chunk_size(c->chunk); emit_u16(c, 0, n->line);
            emit(c, OP_POP, n->line);
            c->loop = &lc;
            cstmt(c, n->b);
            c->loop = lc.prev;
            lc.continue_target = chunk_size(c->chunk);
            emit(c, OP_LOOP, n->line);
            int back = chunk_size(c->chunk) + 2 - start;
            emit_u16(c, back, n->line);
            chunk_patch_u16(c->chunk, jend, chunk_size(c->chunk));
            emit(c, OP_POP, n->line);
            for (int i = 0; i < lc.nbreaks; i++) chunk_patch_u16(c->chunk, lc.breaks[i], chunk_size(c->chunk));
            for (int i = 0; i < lc.ncontinues; i++) chunk_patch_u16(c->chunk, lc.continues[i], lc.continue_target);
            free(lc.breaks); free(lc.continues); break;
        }
        case N_FOR: {
            if (n->a->kind != N_BIN || n->a->op != T_DOTDOT) { c->ok = 0; break; }
            cexpr(c, n->a->a);
            int idx_i = chunk_name(c->chunk, n->sval);
            emit(c, OP_DEFINE_GLOBAL, n->line); emit_u16(c, idx_i, n->line);

            LoopCtx lc = {0}; lc.prev = c->loop;
            int start = chunk_size(c->chunk);
            emit(c, OP_GET_GLOBAL, n->line); emit_u16(c, idx_i, n->line);
            cexpr(c, n->a->b);
            emit(c, OP_LT, n->line);
            emit(c, OP_JUMP_IF_FALSE, n->line);
            int jend = chunk_size(c->chunk); emit_u16(c, 0, n->line);
            emit(c, OP_POP, n->line);

            c->loop = &lc;
            cstmt(c, n->b);
            c->loop = lc.prev;
            lc.continue_target = chunk_size(c->chunk);
            emit(c, OP_GET_GLOBAL, n->line); emit_u16(c, idx_i, n->line);
            int cidx = chunk_const(c->chunk, v_int(1));
            emit(c, OP_CONST, n->line); emit_u16(c, cidx, n->line);
            emit(c, OP_ADD, n->line);
            emit(c, OP_SET_GLOBAL, n->line); emit_u16(c, idx_i, n->line);
            emit(c, OP_POP, n->line);

            emit(c, OP_LOOP, n->line);
            int back = chunk_size(c->chunk) + 2 - start;
            emit_u16(c, back, n->line);
            chunk_patch_u16(c->chunk, jend, chunk_size(c->chunk));
            emit(c, OP_POP, n->line);
            for (int i = 0; i < lc.nbreaks; i++) chunk_patch_u16(c->chunk, lc.breaks[i], chunk_size(c->chunk));
            for (int i = 0; i < lc.ncontinues; i++) chunk_patch_u16(c->chunk, lc.continues[i], lc.continue_target);
            free(lc.breaks); free(lc.continues); break;
        }
        case N_BREAK: {
            if (!c->loop) { c->ok = 0; break; }
            emit(c, OP_JUMP, n->line);
            int j = chunk_size(c->chunk); emit_u16(c, 0, n->line);
            lc_add(c->loop, j, 1); break;
        }
        case N_CONTINUE: {
            if (!c->loop) { c->ok = 0; break; }
            emit(c, OP_JUMP, n->line);
            int j = chunk_size(c->chunk); emit_u16(c, 0, n->line);
            lc_add(c->loop, j, 0); break;
        }
        case N_RETURN: {
            if (n->a) cexpr(c, n->a);
            else emit(c, OP_NULL, n->line);
            emit(c, OP_RETURN, n->line); break;
        }
        case N_BLOCK: cblock(c, n); break;
        default: c->ok = 0; break;
    }
}

static void cblock(C *c, Node *block) {
    for (int i = 0; i < block->nitems; i++) {
        if (!c->ok) return;
        cstmt(c, block->items[i]);
    }
}

Chunk *compile_prog(Node *prog, int *ok, int *n_globals) {
    *ok = 0;
    *n_globals = 0;
    if (scan_unsupported(prog)) return NULL;
        C c = { .chunk = chunk_new(), .ok = 1, .loop = NULL, .slots = NULL, .nslots = 0, .capslots = 0, .is_function = 0 };
    cblock(&c, prog);
    emit(&c, OP_HALT, 0);
    if (!c.ok) {
        for (int i = 0; i < c.nslots; i++) free((void*)c.slots[i]);
        free(c.slots);
        return NULL;
    }
    *ok = 1;
    *n_globals = c.nslots;
    for (int i = 0; i < c.nslots; i++) free((void*)c.slots[i]);
    free(c.slots);
    return c.chunk;
}

Chunk *compile_fn_body(Node *body, const char **params, int nparams, int *ok) {
    (void)params; (void)nparams;
    *ok = 0;
    if (scan_unsupported(body)) return NULL;
    C c = { .chunk = chunk_new(), .ok = 1, .loop = NULL, .slots = NULL, .nslots = 0, .capslots = 0, .is_function = 1 };
    cblock(&c, body);
    emit(&c, OP_NULL, 0);
    emit(&c, OP_RETURN, 0);
    if (!c.ok) return NULL;
    *ok = 1;
    return c.chunk;
}