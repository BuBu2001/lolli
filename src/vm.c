#include "lolli.h"
#include <string.h>
#include <stdlib.h>

/* ---------- Chunk: реализация (структура в lolli.h) ---------- */

Chunk *chunk_new(void) {
    ObjChunk *c = gc_alloc(sizeof(ObjChunk), OBJ_CHUNK);
    return (Chunk*)c;
}

void chunk_emit(Chunk *c, uint8_t byte, int line) {
    ObjChunk *oc = (ObjChunk*)c;
    if (oc->count == oc->cap) {
        oc->cap = oc->cap ? oc->cap * 2 : 64;
        oc->code = realloc(oc->code, oc->cap);
        if (!oc->code) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
    }
    oc->code[oc->count++] = byte;
    if (oc->nlines == oc->caplines) {
        oc->caplines = oc->caplines ? oc->caplines * 2 : 64;
        oc->lines = realloc(oc->lines, oc->caplines * sizeof(int));
    }
    oc->lines[oc->nlines++] = line;
}

void chunk_patch_u16(Chunk *c, int pos, int value) {
    ObjChunk *oc = (ObjChunk*)c;
    if (pos < 0 || pos + 1 >= oc->count) return;
    oc->code[pos]     = (uint8_t)(value & 0xFF);
    oc->code[pos + 1] = (uint8_t)((value >> 8) & 0xFF);
}

int chunk_const(Chunk *c, Value v) {
    ObjChunk *oc = (ObjChunk*)c;
    for (int i = 0; i < oc->nconst; i++)
        if (v_eq(oc->constants[i], v)) return i;
    if (oc->nconst == oc->capconst) {
        oc->capconst = oc->capconst ? oc->capconst * 2 : 16;
        oc->constants = realloc(oc->constants, oc->capconst * sizeof(Value));
    }
    oc->constants[oc->nconst] = v;
    return oc->nconst++;
}

int chunk_name(Chunk *c, const char *name) {
    ObjChunk *oc = (ObjChunk*)c;
    for (int i = 0; i < oc->nnames; i++)
        if (!strcmp(oc->names[i], name)) return i;
    if (oc->nnames == oc->capnames) {
        oc->capnames = oc->capnames ? oc->capnames * 2 : 16;
        oc->names = realloc(oc->names, oc->capnames * sizeof(char*));
    }
    oc->names[oc->nnames] = strdup(name);
    return oc->nnames++;
}

int chunk_size(Chunk *c) { return ((ObjChunk*)c)->count; }

Value chunk_get_const(Chunk *c, int idx) {
    ObjChunk *oc = (ObjChunk*)c;
    if (idx < 0 || idx >= oc->nconst) return v_null();
    return oc->constants[idx];
}

const char *chunk_get_name(Chunk *c, int idx) {
    ObjChunk *oc = (ObjChunk*)c;
    if (idx < 0 || idx >= oc->nnames) return "";
    return oc->names[idx];
}

uint8_t chunk_at(Chunk *c, int ip) {
    ObjChunk *oc = (ObjChunk*)c;
    if (ip < 0 || ip >= oc->count) return OP_HALT;
    return oc->code[ip];
}

/* ---------- VM loop ---------- */
#define STACK_MAX 512

typedef struct {
    Value stack[STACK_MAX];
    int sp;
    int ip;
    Chunk *chunk;
    Env *env;
    Value *globals;
} VMState;

static void vpush(VMState *vm, Value v) {
    if (vm->sp >= STACK_MAX) lolli_throw_str("VM stack overflow");
    vm->stack[vm->sp++] = v;
}

static Value vpop(VMState *vm) {
    if (vm->sp <= 0) lolli_throw_str("VM stack underflow");
    return vm->stack[--vm->sp];
}

static Value vpeek(VMState *vm, int off) {
    if (vm->sp - 1 - off < 0) lolli_throw_str("VM stack underflow");
    return vm->stack[vm->sp - 1 - off];
}

static inline uint8_t vread_u8(VMState *vm) {
    return ((ObjChunk*)vm->chunk)->code[vm->ip++];
}

static inline int vread_u16(VMState *vm) {
    ObjChunk *oc = (ObjChunk*)vm->chunk;
    int lo = oc->code[vm->ip++];
    int hi = oc->code[vm->ip++];
    return lo | (hi << 8);
}

static Value vbinop(Value l, Value r, OpCode op) {
    switch (op) {
        case OP_ADD:
            if (l.kind == V_BYTES && r.kind == V_BYTES) {
                int total = l.bytes->len + r.bytes->len;
                unsigned char *buf = malloc(total > 0 ? total : 1);
                memcpy(buf, l.bytes->data, l.bytes->len);
                memcpy(buf + l.bytes->len, r.bytes->data, r.bytes->len);
                Value v = v_bytes(buf, total); free(buf); return v;
            }
            if (l.kind == V_STR || r.kind == V_STR) {
                char *ls = v_to_string(l), *rs = v_to_string(r);
                size_t ln = strlen(ls), rn = strlen(rs);
                char *buf = malloc(ln + rn + 1);
                memcpy(buf, ls, ln); memcpy(buf + ln, rs, rn); buf[ln+rn] = 0;
                free(ls); free(rs);
                Value v = v_str(buf); free(buf); return v;
            }
            if (l.kind == V_FLOAT || r.kind == V_FLOAT) return v_float(v_to_double(l) + v_to_double(r));
            return v_int(v_to_int(l) + v_to_int(r));
        case OP_SUB:
            if (l.kind == V_FLOAT || r.kind == V_FLOAT) return v_float(v_to_double(l) - v_to_double(r));
            return v_int(v_to_int(l) - v_to_int(r));
        case OP_MUL:
            if (l.kind == V_FLOAT || r.kind == V_FLOAT) return v_float(v_to_double(l) * v_to_double(r));
            return v_int(v_to_int(l) * v_to_int(r));
        case OP_DIV: return v_float(v_to_double(l) / v_to_double(r));
        case OP_MOD:
            if (v_to_int(r) == 0) lolli_throw_str("division by zero");
            return v_int(v_to_int(l) % v_to_int(r));
        case OP_EQ: return v_bool(v_eq(l, r));
        case OP_NE: return v_bool(!v_eq(l, r));
        case OP_LT: return v_bool(v_to_double(l) <  v_to_double(r));
        case OP_LE: return v_bool(v_to_double(l) <= v_to_double(r));
        case OP_GT: return v_bool(v_to_double(l) >  v_to_double(r));
        case OP_GE: return v_bool(v_to_double(l) >= v_to_double(r));
        default: break;
    }
    return v_null();
}

Value vm_run(Chunk *chunk, Env *env, Value *globals) {
    VMState vm = { .sp = 0, .ip = 0, .chunk = chunk, .env = env, .globals = globals };

    Obj *prev_chunk = t_current_chunk_get();
    t_current_chunk_set((Obj*)chunk);

    Value result = v_null();

    for (;;) {
        uint8_t op = vread_u8(&vm);
        switch (op) {
            case OP_CONST: vpush(&vm, chunk_get_const(vm.chunk, vread_u16(&vm))); break;
            case OP_NULL:  vpush(&vm, v_null()); break;
            case OP_TRUE:  vpush(&vm, v_bool(true)); break;
            case OP_FALSE: vpush(&vm, v_bool(false)); break;
            case OP_POP:   (void)vpop(&vm); break;

            case OP_GET_GLOBAL: {
                const char *name = chunk_get_name(vm.chunk, vread_u16(&vm));
                Value *v = env_find(vm.env, name);
                if (!v) {
                    char buf[256];
                    snprintf(buf, sizeof buf, "undefined variable '%s'", name);
                    lolli_throw_str(buf);
                }
                vpush(&vm, *v);
                break;
            }
            case OP_SET_GLOBAL: {
                const char *name = chunk_get_name(vm.chunk, vread_u16(&vm));
                env_assign(vm.env, name, vpeek(&vm, 0));
                break;
            }
            case OP_DEFINE_GLOBAL: {
                const char *name = chunk_get_name(vm.chunk, vread_u16(&vm));
                env_define(vm.env, name, vpop(&vm));
                break;
            }

            case OP_GET_GS: {
                int k = vread_u16(&vm);
                vpush(&vm, vm.globals[k]);
                break;
            }
            case OP_SET_GS: {
                int k = vread_u16(&vm);
                vm.globals[k] = vpeek(&vm, 0);
                break;
            }
            case OP_DEF_GS: {
                int k = vread_u16(&vm);
                vm.globals[k] = vpop(&vm);
                break;
            }
            case OP_DEF_GS_AND_ENV: {
                int k = vread_u16(&vm);
                int nidx = vread_u16(&vm);
                Value v = vpop(&vm);
                vm.globals[k] = v;
                env_define(vm.env, chunk_get_name(vm.chunk, nidx), v);
                break;
            }
            case OP_SET_GS_AND_ENV: {
                int k = vread_u16(&vm);
                int nidx = vread_u16(&vm);
                Value v = vpeek(&vm, 0);
                vm.globals[k] = v;
                env_assign(vm.env, chunk_get_name(vm.chunk, nidx), v);
                break;
            }

            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
            case OP_EQ:  case OP_NE:  case OP_LT:  case OP_LE:  case OP_GT: case OP_GE: {
                Value r = vpop(&vm);
                Value l = vpop(&vm);
                int need_gc = (l.kind == V_STR || l.kind == V_BYTES ||
                               r.kind == V_STR || r.kind == V_BYTES);
                if (need_gc) { push_root(l); push_root(r); }
                Value res = vbinop(l, r, (OpCode)op);
                if (need_gc) { pop_root(); pop_root(); }
                vpush(&vm, res);
                break;
            }

            case OP_NEG: {
                Value v = vpop(&vm);
                vpush(&vm, v.kind == V_FLOAT ? v_float(-v.f) : v_int(-v_to_int(v)));
                break;
            }
            case OP_NOT: {
                Value v = vpop(&vm);
                vpush(&vm, v_bool(!v_truthy(v)));
                break;
            }

            case OP_JUMP:          vm.ip = vread_u16(&vm); break;
            case OP_JUMP_IF_FALSE: {
                int off = vread_u16(&vm);
                if (!v_truthy(vpeek(&vm, 0))) vm.ip = off;
                break;
            }
            case OP_JUMP_IF_TRUE: {
                int off = vread_u16(&vm);
                if (v_truthy(vpeek(&vm, 0))) vm.ip = off;
                break;
            }
            case OP_LOOP: { int off = vread_u16(&vm); vm.ip -= off; break; }

            case OP_LIST: {
                int n = vread_u16(&vm);
                Value lst = v_list(); push_root(lst);
                for (int i = 0; i < n; i++) {
                    Value item = vm.stack[vm.sp - n + i];
                    push_root(item);
                    bi_push(NULL, (Value[]){lst, item}, 2);
                    pop_root();
                }
                vm.sp -= n;
                pop_root();
                vpush(&vm, lst);
                break;
            }

            case OP_MAP: {
                int n = vread_u16(&vm);
                Value m = v_map(); push_root(m);
                for (int i = 0; i < n; i++) {
                    Value k = vm.stack[vm.sp - n*2 + i*2];
                    Value v = vm.stack[vm.sp - n*2 + i*2 + 1];
                    push_root(k); push_root(v);
                    map_set_export(m.map, k, v);
                    pop_root(); pop_root();
                }
                vm.sp -= n * 2;
                pop_root();
                vpush(&vm, m);
                break;
            }

            case OP_INDEX: {
                Value ix = vpop(&vm);
                Value c = vpop(&vm);
                push_root(c); push_root(ix);
                Value res = v_null();
                if (c.kind == V_LIST) {
                    long long i = v_to_int(ix);
                    if (i < 0 || i >= c.list->len) lolli_throw_str("index out of range");
                    res = c.list->items[i];
                } else if (c.kind == V_MAP) {
                    res = map_get_export(c, ix);
                } else if (c.kind == V_STR) {
                    long long i = v_to_int(ix);
                    if (i < 0 || i >= c.str->len) lolli_throw_str("index out of range");
                    char buf[2] = { c.str->chars[i], 0 };
                    res = v_str(buf);
                } else if (c.kind == V_BYTES) {
                    long long i = v_to_int(ix);
                    if (i < 0 || i >= c.bytes->len) lolli_throw_str("index out of range");
                    res = v_int(c.bytes->data[i]);
                } else {
                    lolli_throw_str("cannot index value");
                }
                pop_root(); pop_root();
                vpush(&vm, res);
                break;
            }

            case OP_RANGE: {
                Value r = vpop(&vm);
                Value l = vpop(&vm);
                push_root(l); push_root(r);
                Value res = v_range(v_to_int(l), v_to_int(r));
                pop_root(); pop_root();
                vpush(&vm, res);
                break;
            }

            case OP_CALL: {
                int nargs = vread_u8(&vm);
                Value callee = vpeek(&vm, nargs);
                Value *args = &vm.stack[vm.sp - nargs];
                push_root(callee);
                for (int i = 0; i < nargs; i++) push_root(args[i]);
                Value r = call_value(callee, args, nargs);
                for (int i = 0; i < nargs; i++) pop_root();
                pop_root();
                vm.sp -= nargs + 1;
                vpush(&vm, r);
                break;
            }

            case OP_METHOD: {
                int nargs = vread_u8(&vm);
                int name_idx = vread_u16(&vm);
                const char *method = chunk_get_name(vm.chunk, name_idx);
                Value obj = vpeek(&vm, nargs);
                Value *args = &vm.stack[vm.sp - nargs];
                push_root(obj);
                for (int i = 0; i < nargs; i++) push_root(args[i]);
                Value r = call_builtin_method(obj, method, args, nargs);
                for (int i = 0; i < nargs; i++) pop_root();
                pop_root();
                vm.sp -= nargs + 1;
                vpush(&vm, r);
                break;
            }

            case OP_FN: {
                int const_idx = vread_u16(&vm);
                Value tmpl_val = chunk_get_const(vm.chunk, const_idx);
                if (tmpl_val.kind != V_FN) lolli_throw_str("OP_FN expects fn constant");
                ObjFn *tmpl = tmpl_val.fn;
                ObjFn *clone = gc_alloc(sizeof(ObjFn), OBJ_FN);
                clone->name     = tmpl->name;
                clone->params   = tmpl->params;
                clone->nparams  = tmpl->nparams;
                clone->body     = tmpl->body;
                clone->code     = tmpl->code;
                clone->closure  = vm.env;
                Value fv = {0}; fv.kind = V_FN; fv.fn = clone;
                vpush(&vm, fv);
                break;
            }

            case OP_RETURN: result = vpop(&vm); goto done;
            case OP_HALT:   result = v_null();  goto done;

            default:
                lolli_throw_str("VM: unknown opcode");
                result = v_null();
                goto done;
        }
    }

done:
    t_current_chunk_set(prev_chunk);
    return result;
}