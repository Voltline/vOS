// tgsi_emit.inc - TGSI text IR backend for vslc (included by vslc.c).
// Emits VERT / FRAG TGSI strings alongside the C11 software shaders so Vitra
// automatically accelerates .vsl pipelines on Virgl / VirtIO-GPU 3D when available
// and falls back seamlessly to C11 when a construct is unsupported or no GPU exists.

typedef struct {
    char *data;
    size_t len, cap;
} TStrBuf;

static void tsb_append(TStrBuf *b, const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); return; }
    if (b->len + (size_t)n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 1024;
        while (ncap < b->len + (size_t)n + 1) ncap *= 2;
        b->data = realloc(b->data, ncap);
        if (!b->data) die("out of memory");
        b->cap = ncap;
    }
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap2);
    b->len += (size_t)n;
    va_end(ap2);
}

static int ty_floats(Type t)
{
    switch (t.kind) {
    case TY_F32: case TY_I32: case TY_U32: case TY_BOOL: return 1;
    case TY_VEC2: return 2;
    case TY_VEC3: return 3;
    case TY_VEC4: return 4;
    case TY_MAT4: return 16;
    default: return 0;
    }
}

typedef struct {
    char name[128];
    Type type;
    int temp;      // first TEMP register index (mat4 uses 4 consecutive TEMPs)
    bool is_const; // true if bound to a helper argument temp (don't mutate caller)
} TVar;

typedef struct {
    float v[4];
} TImm;

typedef struct {
    const Program *prog;
    FnStage stage;
    TStrBuf body;
    bool ok;
    int next_temp;
    int max_temp;
    TVar vars[128];
    int nvars;
    int var_base;
    int var_marks[16];
    int scope_depth;
    TImm imms[128];
    int nimms;
    int const_floats[4];
    int ret_temp;
    bool in_helper;
    bool helper_returned;
    int varying_out_reg[16]; // VS: OUT index for each declared varying
} TGen;

static int t_alloc(TGen *g, int n)
{
    int r = g->next_temp;
    g->next_temp += n;
    if (g->next_temp > g->max_temp) g->max_temp = g->next_temp;
    if (g->next_temp > 256) g->ok = false;
    return r;
}

static int t_imm_idx(TGen *g, float x, float y, float z, float w)
{
    for (int i = 0; i < g->nimms; i++) {
        if (g->imms[i].v[0] == x && g->imms[i].v[1] == y &&
            g->imms[i].v[2] == z && g->imms[i].v[3] == w)
            return i;
    }
    if (g->nimms >= 128) { g->ok = false; return 0; }
    int idx = g->nimms++;
    g->imms[idx].v[0] = x;
    g->imms[idx].v[1] = y;
    g->imms[idx].v[2] = z;
    g->imms[idx].v[3] = w;
    return idx;
}

static void t_imm_vec(TGen *g, int dst, float x, float y, float z, float w)
{
    int idx = t_imm_idx(g, x, y, z, w);
    tsb_append(&g->body, "MOV TEMP[%d], IMM[%d]\n", dst, idx);
}

static const char *t_mask_n(int n)
{
    if (n == 1) return "x";
    if (n == 2) return "xy";
    if (n == 3) return "xyz";
    return "xyzw";
}

static const char *t_swz_n(int n)
{
    if (n == 1) return "xxxx";
    if (n == 2) return "xyyy";
    if (n == 3) return "xyzz";
    return "xyzw";
}

static int t_swz_char(char c)
{
    switch (c) {
    case 'x': case 'r': return 0;
    case 'y': case 'g': return 1;
    case 'z': case 'b': return 2;
    case 'w': case 'a': return 3;
    default: return -1;
    }
}

static const TVar *t_find_var(const TGen *g, const char *name)
{
    for (int i = g->nvars - 1; i >= g->var_base; i--) {
        if (!strcmp(g->vars[i].name, name)) return &g->vars[i];
    }
    return NULL;
}

static void t_push_var(TGen *g, const char *name, Type t, int temp)
{
    if (g->nvars >= 128) { g->ok = false; return; }
    TVar *v = &g->vars[g->nvars++];
    snprintf(v->name, sizeof(v->name), "%s", name);
    v->type = t;
    v->temp = temp;
    v->is_const = false;
}

static int t_find_uniform_field(const Program *p, const char *uname, const char *fname,
                                int *out_slot, int *out_foff, Type *out_type)
{
    for (int i = 0; i < p->nuniforms; i++) {
        const UniformDecl *u = &p->uniforms[i];
        if (strcmp(u->name, uname) != 0) continue;
        int foff = 0;
        for (int f = 0; f < u->nfields; f++) {
            int nf = ty_floats(u->fields[f].type);
            if (!strcmp(u->fields[f].name, fname)) {
                *out_slot = u->slot;
                *out_foff = foff;
                *out_type = u->fields[f].type;
                return 0;
            }
            foff += nf;
        }
    }
    return -1;
}

static void t_load_uniform(TGen *g, int slot, int foff, Type ft, int dst)
{
    static const char ch[4] = {'x', 'y', 'z', 'w'};
    int nf = ty_floats(ft);
    int nregs = (ft.kind == TY_MAT4) ? 4 : 1;
    int base_off = foff;
    for (int r = 0; r < nregs; r++) {
        int comps = (ft.kind == TY_MAT4) ? 4 : nf;
        int dst_r = dst + r;
        int off = base_off + r * 4;
        int c0 = off / 4;
        int s0 = off % 4;
        if (s0 + comps <= 4) {
            char swz[5] = {0};
            for (int k = 0; k < 4; k++) swz[k] = ch[k < comps ? s0 + k : s0 + comps - 1];
            tsb_append(&g->body, "MOV TEMP[%d].%s, CONST[%d][%d].%s\n",
                       dst_r, t_mask_n(comps), slot, c0, swz);
        } else {
            for (int k = 0; k < comps; k++) {
                int cr = (off + k) / 4;
                int cs = (off + k) % 4;
                char sc = ch[cs];
                tsb_append(&g->body, "MOV TEMP[%d].%c, CONST[%d][%d].%c%c%c%c\n",
                           dst_r, ch[k], slot, cr, sc, sc, sc, sc);
            }
        }
    }
}

static void t_splat_if_scalar(TGen *g, int reg, Type t, int want_w)
{
    if (want_w > 1 && ty_vec_len(t) == 1) {
        tsb_append(&g->body, "MOV TEMP[%d].%s, TEMP[%d].xxxx\n", reg, t_mask_n(want_w), reg);
    }
}

static int t_emit_expr(TGen *g, const Expr *e);
static void t_emit_stmt(TGen *g, const Stmt *st);

static int t_emit_helper(TGen *g, const FuncDecl *fn, const Expr *call)
{
    int saved_base = g->var_base;
    int saved_nvars = g->nvars;
    int saved_ret = g->ret_temp;
    bool saved_in = g->in_helper;
    bool saved_hr = g->helper_returned;
    int nret = fn->ret.kind == TY_MAT4 ? 4 : 1;
    int ret_r = t_alloc(g, nret);

    // Evaluate args in caller's scope before entering helper scope
    int arg_temps[16];
    if (call->nargs > 16 || call->nargs != fn->nparams) { g->ok = false; return t_alloc(g, 1); }
    for (int i = 0; i < call->nargs; i++) {
        int r = t_emit_expr(g, call->args[i]);
        if (call->args[i]->kind == EX_IDENT) {
            // A variable's own register: the helper gets a copy, since it may assign its parameter
            int n = call->args[i]->type.kind == TY_MAT4 ? 4 : 1;
            int c = t_alloc(g, n);
            for (int k = 0; k < n; k++) tsb_append(&g->body, "MOV TEMP[%d], TEMP[%d]\n", c + k, r + k);
            r = c;
        }
        arg_temps[i] = r;
    }
    g->var_base = g->nvars;
    for (int i = 0; i < fn->nparams; i++) {
        t_push_var(g, fn->params[i].name, fn->params[i].type, arg_temps[i]);
    }
    g->ret_temp = ret_r;
    g->in_helper = true;
    g->helper_returned = false;
    t_emit_stmt(g, fn->body);

    g->nvars = saved_nvars;
    g->var_base = saved_base;
    g->ret_temp = saved_ret;
    g->in_helper = saved_in;
    g->helper_returned = saved_hr;
    return ret_r;
}

static int t_emit_vec_ctor(TGen *g, int width, const Expr *e)
{
    static const char ch[4] = {'x', 'y', 'z', 'w'};
    int dst = t_alloc(g, 1);
    int out_c = 0;
    for (int i = 0; i < e->nargs && out_c < width; i++) {
        const Expr *a = e->args[i];
        int ar = t_emit_expr(g, a);
        int aw = ty_vec_len(a->type);
        if (aw <= 1) aw = 1;
        for (int k = 0; k < aw && out_c < width; k++) {
            char sc = ch[k];
            tsb_append(&g->body, "MOV TEMP[%d].%c, TEMP[%d].%c%c%c%c\n", dst, ch[out_c], ar, sc, sc, sc, sc);
            out_c++;
        }
    }
    while (out_c < width) {
        int z = t_imm_idx(g, 0.0f, 0.0f, 0.0f, 0.0f);
        tsb_append(&g->body, "MOV TEMP[%d].%c, IMM[%d].xxxx\n", dst, ch[out_c], z);
        out_c++;
    }
    return dst;
}

static int t_emit_expr(TGen *g, const Expr *e)
{
    if (!g->ok || !e) return t_alloc(g, 1);

    switch (e->kind) {
    case EX_INT: {
        int r = t_alloc(g, 1);
        float fv = (float)e->ival;
        t_imm_vec(g, r, fv, fv, fv, fv);
        return r;
    }
    case EX_FLOAT: {
        int r = t_alloc(g, 1);
        float fv = (float)e->fval;
        t_imm_vec(g, r, fv, fv, fv, fv);
        return r;
    }
    case EX_BOOL: {
        int r = t_alloc(g, 1);
        float fv = e->bval ? 1.0f : 0.0f;
        t_imm_vec(g, r, fv, fv, fv, fv);
        return r;
    }
    case EX_IDENT: {
        const TVar *v = t_find_var(g, e->name);
        if (v) {
            return v->temp;
        }
        const AttrDecl *ad = find_attr(g->prog, e->name);
        if (ad && g->stage == FN_VERTEX) {
            int r = t_alloc(g, 1);
            tsb_append(&g->body, "MOV TEMP[%d], IN[%d]\n", r, ad->loc);
            return r;
        }
        const VaryingDecl *vd = find_varying(g->prog, e->name);
        if (vd) {
            int r = t_alloc(g, 1);
            if (g->stage == FN_FRAGMENT) {
                tsb_append(&g->body, "MOV TEMP[%d], IN[%d]\n", r, vd->loc);
            } else {
                tsb_append(&g->body, "MOV TEMP[%d], OUT[%d]\n", r, g->varying_out_reg[vd->loc]);
            }
            return r;
        }
        g->ok = false;
        return t_alloc(g, 1);
    }
    case EX_MEMBER: {
        if (e->lhs->kind == EX_IDENT && find_uniform_slot(g->prog, e->lhs->name) >= 0) {
            int slot = 0, foff = 0;
            Type ft = ty_make(TY_F32);
            if (t_find_uniform_field(g->prog, e->lhs->name, e->name, &slot, &foff, &ft) != 0) {
                g->ok = false;
                return t_alloc(g, 1);
            }
            int r = t_alloc(g, ft.kind == TY_MAT4 ? 4 : 1);
            t_load_uniform(g, slot, foff, ft, r);
            return r;
        }
        int base = t_emit_expr(g, e->lhs);
        int slen = (int)strlen(e->name);
        if (slen < 1 || slen > 4) { g->ok = false; return t_alloc(g, 1); }
        int dst = t_alloc(g, 1);
        char swz[5] = {0};
        for (int i = 0; i < slen; i++) {
            int ci = t_swz_char(e->name[i]);
            if (ci < 0) { g->ok = false; return dst; }
            swz[i] = "xyzw"[ci];
        }
        for (int i = slen; i < 4; i++) swz[i] = swz[slen - 1];
        tsb_append(&g->body, "MOV TEMP[%d].%s, TEMP[%d].%s\n", dst, t_mask_n(slen), base, swz);
        return dst;
    }
    case EX_UNARY: {
        int a = t_emit_expr(g, e->lhs);
        int dst = t_alloc(g, 1);
        if (e->op == TK_MINUS) {
            tsb_append(&g->body, "MOV TEMP[%d], -TEMP[%d]\n", dst, a);
        } else if (e->op == TK_BANG) {
            int z = t_imm_idx(g, 0.0f, 0.0f, 0.0f, 0.0f);
            tsb_append(&g->body, "SEQ TEMP[%d], TEMP[%d], IMM[%d]\n", dst, a, z);
        } else {
            g->ok = false;
        }
        return dst;
    }
    case EX_BINARY: {
        // Handle mat4 * vec4
        if (e->op == TK_STAR && e->lhs->type.kind == TY_MAT4 && e->rhs->type.kind == TY_VEC4) {
            int m = t_emit_expr(g, e->lhs);
            int v = t_emit_expr(g, e->rhs);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "MUL TEMP[%d], TEMP[%d], TEMP[%d].xxxx\n", dst, m + 0, v);
            tsb_append(&g->body, "MAD TEMP[%d], TEMP[%d], TEMP[%d].yyyy, TEMP[%d]\n", dst, m + 1, v, dst);
            tsb_append(&g->body, "MAD TEMP[%d], TEMP[%d], TEMP[%d].zzzz, TEMP[%d]\n", dst, m + 2, v, dst);
            tsb_append(&g->body, "MAD TEMP[%d], TEMP[%d], TEMP[%d].wwww, TEMP[%d]\n", dst, m + 3, v, dst);
            return dst;
        }
        if (e->op == TK_STAR && e->lhs->type.kind == TY_MAT4 && e->rhs->type.kind == TY_MAT4) {
            int A = t_emit_expr(g, e->lhs);
            int B = t_emit_expr(g, e->rhs);
            int dst = t_alloc(g, 4);
            for (int c = 0; c < 4; c++) {
                tsb_append(&g->body, "MUL TEMP[%d], TEMP[%d], TEMP[%d].xxxx\n", dst + c, A + 0, B + c);
                tsb_append(&g->body, "MAD TEMP[%d], TEMP[%d], TEMP[%d].yyyy, TEMP[%d]\n", dst + c, A + 1, B + c, dst + c);
                tsb_append(&g->body, "MAD TEMP[%d], TEMP[%d], TEMP[%d].zzzz, TEMP[%d]\n", dst + c, A + 2, B + c, dst + c);
                tsb_append(&g->body, "MAD TEMP[%d], TEMP[%d], TEMP[%d].wwww, TEMP[%d]\n", dst + c, A + 3, B + c, dst + c);
            }
            return dst;
        }
        int a = t_emit_expr(g, e->lhs);
        int b = t_emit_expr(g, e->rhs);
        int w = ty_vec_len(e->lhs->type);
        int wb = ty_vec_len(e->rhs->type);
        if (wb > w) w = wb;
        if (w < 1) w = 1;
        t_splat_if_scalar(g, a, e->lhs->type, w);
        t_splat_if_scalar(g, b, e->rhs->type, w);
        int dst = t_alloc(g, 1);
        const char *op = NULL;
        switch (e->op) {
        case TK_PLUS:  op = "ADD"; break;
        case TK_MINUS: op = "SUB"; break;
        case TK_STAR:  op = "MUL"; break;
        case TK_SLASH: op = "DIV"; break;
        case TK_LT:    op = "SLT"; break;
        case TK_GE:    op = "SGE"; break;
        case TK_GT:    op = "SLT"; break; // swapped below
        case TK_LE:    op = "SGE"; break; // swapped below
        case TK_EQEQ:  op = "SEQ"; break;
        case TK_NEQ:   op = "SNE"; break;
        case TK_ANDAND: op = "MUL"; break;
        case TK_OROR:   op = "MAX"; break;
        default: g->ok = false; return dst;
        }
        if (e->op == TK_GT || e->op == TK_LE) {
            tsb_append(&g->body, "%s TEMP[%d], TEMP[%d], TEMP[%d]\n", op, dst, b, a);
        } else {
            tsb_append(&g->body, "%s TEMP[%d], TEMP[%d], TEMP[%d]\n", op, dst, a, b);
        }
        return dst;
    }
    case EX_TERNARY: {
        int c = t_emit_expr(g, e->lhs);
        int a = t_emit_expr(g, e->rhs);
        int b = t_emit_expr(g, e->third);
        int dst = t_alloc(g, 1);
        tsb_append(&g->body, "LRP TEMP[%d], TEMP[%d].xxxx, TEMP[%d], TEMP[%d]\n", dst, c, a, b);
        return dst;
    }
    case EX_CALL: {
        const char *name = e->name;
        if (!strcmp(name, "vec2")) return t_emit_vec_ctor(g, 2, e);
        if (!strcmp(name, "vec3")) return t_emit_vec_ctor(g, 3, e);
        if (!strcmp(name, "vec4")) return t_emit_vec_ctor(g, 4, e);
        if (!strcmp(name, "sample") && e->nargs == 2) {
            int slot = find_texture_slot(g->prog, e->args[0]->name);
            if (slot < 0 || g->stage != FN_FRAGMENT) { g->ok = false; return t_alloc(g, 1); }
            int uv = t_emit_expr(g, e->args[1]);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "TEX TEMP[%d], TEMP[%d], SAMP[%d], 2D\n", dst, uv, slot);
            return dst;
        }
        if (!strcmp(name, "dot") && e->nargs == 2) {
            int a = t_emit_expr(g, e->args[0]);
            int b = t_emit_expr(g, e->args[1]);
            int w = ty_vec_len(e->args[0]->type);
            int dst = t_alloc(g, 1);
            const char *dp = w == 2 ? "DP2" : w == 3 ? "DP3" : "DP4";
            tsb_append(&g->body, "%s TEMP[%d], TEMP[%d], TEMP[%d]\n", dp, dst, a, b);
            return dst;
        }
        if (!strcmp(name, "cross") && e->nargs == 2) {
            int a = t_emit_expr(g, e->args[0]);
            int b = t_emit_expr(g, e->args[1]);
            int t = t_alloc(g, 1);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "MUL TEMP[%d].xyz, TEMP[%d].yzxw, TEMP[%d].zxyw\n", t, a, b);
            tsb_append(&g->body, "MAD TEMP[%d].xyz, -TEMP[%d].zxyw, TEMP[%d].yzxw, TEMP[%d]\n", dst, a, b, t);
            return dst;
        }
        if (!strcmp(name, "length") && e->nargs == 1) {
            int a = t_emit_expr(g, e->args[0]);
            int w = ty_vec_len(e->args[0]->type);
            int dst = t_alloc(g, 1);
            const char *dp = w == 2 ? "DP2" : w == 3 ? "DP3" : "DP4";
            tsb_append(&g->body, "%s TEMP[%d], TEMP[%d], TEMP[%d]\n", dp, dst, a, a);
            tsb_append(&g->body, "SQRT TEMP[%d], TEMP[%d].xxxx\n", dst, dst);
            return dst;
        }
        if (!strcmp(name, "normalize") && e->nargs == 1) {
            int a = t_emit_expr(g, e->args[0]);
            int w = ty_vec_len(e->args[0]->type);
            int t = t_alloc(g, 1);
            int dst = t_alloc(g, 1);
            const char *dp = w == 2 ? "DP2" : w == 3 ? "DP3" : "DP4";
            int eps = t_imm_idx(g, 1e-20f, 1e-20f, 1e-20f, 1e-20f);
            tsb_append(&g->body, "%s TEMP[%d], TEMP[%d], TEMP[%d]\n", dp, t, a, a);
            tsb_append(&g->body, "MAX TEMP[%d].x, TEMP[%d].xxxx, IMM[%d].xxxx\n", t, t, eps);
            tsb_append(&g->body, "RSQ TEMP[%d], TEMP[%d].xxxx\n", t, t);
            tsb_append(&g->body, "MUL TEMP[%d].%s, TEMP[%d], TEMP[%d].xxxx\n", dst, t_mask_n(w), a, t);
            return dst;
        }
        if ((!strcmp(name, "min") || !strcmp(name, "max")) && e->nargs == 2) {
            int a = t_emit_expr(g, e->args[0]);
            int b = t_emit_expr(g, e->args[1]);
            int w = ty_vec_len(e->args[0]->type);
            int wb = ty_vec_len(e->args[1]->type);
            if (wb > w) w = wb;
            if (w < 1) w = 1;
            t_splat_if_scalar(g, a, e->args[0]->type, w);
            t_splat_if_scalar(g, b, e->args[1]->type, w);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "%s TEMP[%d], TEMP[%d], TEMP[%d]\n",
                       !strcmp(name, "min") ? "MIN" : "MAX", dst, a, b);
            return dst;
        }
        if (!strcmp(name, "clamp") && e->nargs == 3) {
            int x = t_emit_expr(g, e->args[0]);
            int lo = t_emit_expr(g, e->args[1]);
            int hi = t_emit_expr(g, e->args[2]);
            int w = ty_vec_len(e->args[0]->type);
            if (w < 1) w = 1;
            t_splat_if_scalar(g, lo, e->args[1]->type, w);
            t_splat_if_scalar(g, hi, e->args[2]->type, w);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "MAX TEMP[%d], TEMP[%d], TEMP[%d]\n", dst, x, lo);
            tsb_append(&g->body, "MIN TEMP[%d], TEMP[%d], TEMP[%d]\n", dst, dst, hi);
            return dst;
        }
        if (!strcmp(name, "mix") && e->nargs == 3) {
            int a = t_emit_expr(g, e->args[0]);
            int b = t_emit_expr(g, e->args[1]);
            int t = t_emit_expr(g, e->args[2]);
            int w = ty_vec_len(e->args[0]->type);
            if (w < 1) w = 1;
            t_splat_if_scalar(g, t, e->args[2]->type, w);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "LRP TEMP[%d], TEMP[%d], TEMP[%d], TEMP[%d]\n", dst, t, b, a);
            return dst;
        }
        if (!strcmp(name, "pow") && e->nargs == 2) {
            int a = t_emit_expr(g, e->args[0]);
            int b = t_emit_expr(g, e->args[1]);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "POW TEMP[%d], TEMP[%d].xxxx, TEMP[%d].xxxx\n", dst, a, b);
            return dst;
        }
        if (!strcmp(name, "abs") && e->nargs == 1) {
            int a = t_emit_expr(g, e->args[0]);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "ABS TEMP[%d], TEMP[%d]\n", dst, a);
            return dst;
        }
        if (!strcmp(name, "floor") && e->nargs == 1) {
            int a = t_emit_expr(g, e->args[0]);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "FLR TEMP[%d], TEMP[%d]\n", dst, a);
            return dst;
        }
        if (!strcmp(name, "fract") && e->nargs == 1) {
            int a = t_emit_expr(g, e->args[0]);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "FRC TEMP[%d], TEMP[%d]\n", dst, a);
            return dst;
        }
        if (!strcmp(name, "sqrt") && e->nargs == 1) {
            int a = t_emit_expr(g, e->args[0]);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "SQRT TEMP[%d], TEMP[%d].xxxx\n", dst, a);
            return dst;
        }
        if (!strcmp(name, "sin") && e->nargs == 1) {
            int a = t_emit_expr(g, e->args[0]);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "SIN TEMP[%d], TEMP[%d].xxxx\n", dst, a);
            return dst;
        }
        if (!strcmp(name, "cos") && e->nargs == 1) {
            int a = t_emit_expr(g, e->args[0]);
            int dst = t_alloc(g, 1);
            tsb_append(&g->body, "COS TEMP[%d], TEMP[%d].xxxx\n", dst, a);
            return dst;
        }
        if (!strcmp(name, "reflect") && e->nargs == 2) {
            int ii = t_emit_expr(g, e->args[0]);
            int nn = t_emit_expr(g, e->args[1]);
            int d = t_alloc(g, 1);
            int dst = t_alloc(g, 1);
            int two = t_imm_idx(g, 2.0f, 2.0f, 2.0f, 2.0f);
            tsb_append(&g->body, "DP3 TEMP[%d], TEMP[%d], TEMP[%d]\n", d, nn, ii);
            tsb_append(&g->body, "MUL TEMP[%d].x, TEMP[%d].xxxx, IMM[%d].xxxx\n", d, d, two);
            tsb_append(&g->body, "MAD TEMP[%d].xyz, -TEMP[%d].xxxx, TEMP[%d], TEMP[%d]\n", dst, d, nn, ii);
            return dst;
        }
        if (!strcmp(name, "smoothstep") && e->nargs == 3) {
            int e0 = t_emit_expr(g, e->args[0]);
            int e1 = t_emit_expr(g, e->args[1]);
            int x = t_emit_expr(g, e->args[2]);
            int t = t_alloc(g, 1), d = t_alloc(g, 1), s = t_alloc(g, 1), dst = t_alloc(g, 1);
            int c01 = t_imm_idx(g, 0.0f, 1.0f, -2.0f, 3.0f);
            tsb_append(&g->body, "SUB TEMP[%d].x, TEMP[%d].xxxx, TEMP[%d].xxxx\n", t, x, e0);
            tsb_append(&g->body, "SUB TEMP[%d].x, TEMP[%d].xxxx, TEMP[%d].xxxx\n", d, e1, e0);
            tsb_append(&g->body, "DIV TEMP[%d].x, TEMP[%d].xxxx, TEMP[%d].xxxx\n", t, t, d);
            tsb_append(&g->body, "MAX TEMP[%d].x, TEMP[%d].xxxx, IMM[%d].xxxx\n", t, t, c01);
            tsb_append(&g->body, "MIN TEMP[%d].x, TEMP[%d].xxxx, IMM[%d].yyyy\n", t, t, c01);
            tsb_append(&g->body, "MUL TEMP[%d].x, TEMP[%d].xxxx, TEMP[%d].xxxx\n", s, t, t);
            tsb_append(&g->body, "MAD TEMP[%d].x, TEMP[%d].xxxx, IMM[%d].zzzz, IMM[%d].wwww\n", t, t, c01, c01);
            tsb_append(&g->body, "MUL TEMP[%d], TEMP[%d].xxxx, TEMP[%d].xxxx\n", dst, s, t);
            return dst;
        }
        // User helper function inline
        for (int i = 0; i < g->prog->nfuncs; i++) {
            const FuncDecl *fn = &g->prog->funcs[i];
            if (fn->stage == FN_HELPER && !strcmp(fn->name, name)) {
                return t_emit_helper(g, fn, e);
            }
        }
        g->ok = false;
        return t_alloc(g, 1);
    }
    }
    g->ok = false;
    return t_alloc(g, 1);
}

static void t_emit_assign_target(TGen *g, const Expr *lhs, int rhs, Type rhs_type, TokKind op)
{
    int src = rhs;
    if (op != TK_EQ) {
        int cur = t_emit_expr(g, lhs);
        int tmp = t_alloc(g, 1);
        int w = ty_vec_len(lhs->type);
        if (w < 1) w = 1;
        t_splat_if_scalar(g, rhs, rhs_type, w);
        const char *ins = op == TK_PLUSEQ ? "ADD" : op == TK_MINUSEQ ? "SUB" : op == TK_STAREQ ? "MUL" : "DIV";
        tsb_append(&g->body, "%s TEMP[%d], TEMP[%d], TEMP[%d]\n", ins, tmp, cur, rhs);
        src = tmp;
    }
    if (lhs->kind == EX_IDENT) {
        const TVar *v = t_find_var(g, lhs->name);
        if (v) {
            int nregs = v->type.kind == TY_MAT4 ? 4 : 1;
            for (int r = 0; r < nregs; r++)
                tsb_append(&g->body, "MOV TEMP[%d], TEMP[%d]\n", v->temp + r, src + r);
            return;
        }
        const VaryingDecl *vd = find_varying(g->prog, lhs->name);
        if (vd && g->stage == FN_VERTEX) {
            tsb_append(&g->body, "MOV OUT[%d].%s, TEMP[%d].%s\n",
                       g->varying_out_reg[vd->loc], t_mask_n(vd->comps), src, t_swz_n(vd->comps));
            return;
        }
    } else if (lhs->kind == EX_MEMBER && lhs->lhs->kind == EX_IDENT) {
        const TVar *v = t_find_var(g, lhs->lhs->name);
        if (v && strlen(lhs->name) == 1) {
            int ci = t_swz_char(lhs->name[0]);
            if (ci >= 0) {
                tsb_append(&g->body, "MOV TEMP[%d].%c, TEMP[%d].xxxx\n", v->temp, "xyzw"[ci], src);
                return;
            }
        }
    }
    g->ok = false;
}

static void t_emit_stmt(TGen *g, const Stmt *st)
{
    if (!g->ok || !st) return;
    switch (st->kind) {
    // The temporaries of an expression are free again once its statement is done, and those of
    // a block's variables once the block is; only variables declared outside keep theirs
    case ST_BLOCK: {
        int mark = g->nvars;
        int tmark = g->next_temp;
        for (int i = 0; i < st->nbody; i++) {
            t_emit_stmt(g, st->body[i]);
            if (g->in_helper && g->helper_returned) break;
        }
        g->nvars = mark;
        g->next_temp = tmark;
        break;
    }
    case ST_LET: {
        int nregs = st->type.kind == TY_MAT4 ? 4 : 1;
        int r = t_alloc(g, nregs);
        int rhs = t_emit_expr(g, st->rhs);
        for (int k = 0; k < nregs; k++) {
            tsb_append(&g->body, "MOV TEMP[%d], TEMP[%d]\n", r + k, rhs + k);
        }
        g->next_temp = r + nregs;
        t_push_var(g, st->name, st->type, r);
        break;
    }
    case ST_ASSIGN: {
        int tmark = g->next_temp;
        int rhs = t_emit_expr(g, st->rhs);
        t_emit_assign_target(g, st->lhs, rhs, st->rhs->type, st->op);
        g->next_temp = tmark;
        break;
    }
    case ST_IF: {
        int tmark = g->next_temp;
        int c = t_emit_expr(g, st->cond);
        int z = t_imm_idx(g, 0.0f, 0.0f, 0.0f, 0.0f);
        int bt = t_alloc(g, 1);
        tsb_append(&g->body, "SNE TEMP[%d].x, TEMP[%d].xxxx, IMM[%d].xxxx\n", bt, c, z);
        tsb_append(&g->body, "IF TEMP[%d].xxxx\n", bt);
        g->next_temp = tmark;
        t_emit_stmt(g, st->then_s);
        g->next_temp = tmark;
        if (st->else_s) {
            tsb_append(&g->body, "ELSE\n");
            t_emit_stmt(g, st->else_s);
            g->next_temp = tmark;
        }
        tsb_append(&g->body, "ENDIF\n");
        break;
    }
    case ST_WHILE: {
        int z = t_imm_idx(g, 0.0f, 0.0f, 0.0f, 0.0f);
        tsb_append(&g->body, "BGNLOOP\n");
        int c = t_emit_expr(g, st->cond);
        int bt = t_alloc(g, 1);
        tsb_append(&g->body, "SEQ TEMP[%d].x, TEMP[%d].xxxx, IMM[%d].xxxx\n", bt, c, z);
        tsb_append(&g->body, "IF TEMP[%d].xxxx\nBRK\nENDIF\n", bt);
        t_emit_stmt(g, st->then_s);
        tsb_append(&g->body, "ENDLOOP\n");
        break;
    }
    case ST_FOR:
        g->ok = false; // complex for-loops fall back to C11 shader
        break;
    case ST_BREAK:
        tsb_append(&g->body, "BRK\n");
        break;
    case ST_CONTINUE:
        tsb_append(&g->body, "CONT\n");
        break;
    case ST_DISCARD:
        tsb_append(&g->body, "KILL\n");
        break;
    case ST_RETURN: {
        if (g->in_helper) {
            if (st->rhs) {
                int r = t_emit_expr(g, st->rhs);
                int n = st->rhs->type.kind == TY_MAT4 ? 4 : 1;
                for (int k = 0; k < n; k++) tsb_append(&g->body, "MOV TEMP[%d], TEMP[%d]\n", g->ret_temp + k, r + k);
            }
            g->helper_returned = true;
            break;
        }
        int r = t_emit_expr(g, st->rhs);
        tsb_append(&g->body, "MOV OUT[0], TEMP[%d]\n", r);
        tsb_append(&g->body, "END\n");
        break;
    }
    case ST_EXPR:
        (void)t_emit_expr(g, st->lhs);
        break;
    }
}

static char *build_tgsi_stage(const Program *prog, FnStage stage)
{
    TGen g;
    memset(&g, 0, sizeof(g));
    g.prog = prog;
    g.stage = stage;
    g.ok = true;

    for (int i = 0; i < prog->nuniforms; i++) {
        const UniformDecl *u = &prog->uniforms[i];
        int total = 0;
        for (int f = 0; f < u->nfields; f++) total += ty_floats(u->fields[f].type);
        g.const_floats[u->slot] = total;
    }

    if (stage == FN_VERTEX) {
        for (int i = 0; i < prog->nvaryings_decl; i++) {
            g.varying_out_reg[prog->varyings[i].loc] = 1 + i;
        }
    }

    const FuncDecl *fn = stage == FN_VERTEX ? &prog->funcs[prog->vs_idx] : &prog->funcs[prog->fs_idx];
    t_emit_stmt(&g, fn->body);
    if (!g.ok) {
        free(g.body.data);
        return NULL;
    }

    TStrBuf out;
    memset(&out, 0, sizeof(out));
    if (stage == FN_VERTEX) {
        tsb_append(&out, "VERT\n");
        for (int i = 0; i < prog->nattrs; i++) {
            tsb_append(&out, "DCL IN[%d]\n", prog->attrs[i].loc);
        }
        tsb_append(&out, "DCL OUT[0], POSITION\n");
        for (int i = 0; i < prog->nvaryings_decl; i++) {
            tsb_append(&out, "DCL OUT[%d], GENERIC[%d]\n", 1 + i, prog->varyings[i].loc);
        }
    } else {
        tsb_append(&out, "FRAG\n");
        tsb_append(&out, "PROPERTY FS_COORD_ORIGIN UPPER_LEFT\n");
        tsb_append(&out, "PROPERTY FS_COORD_PIXEL_CENTER HALF_INTEGER\n");
        for (int i = 0; i < prog->nvaryings_decl; i++) {
            tsb_append(&out, "DCL IN[%d], GENERIC[%d], PERSPECTIVE\n",
                       prog->varyings[i].loc, prog->varyings[i].loc);
        }
        tsb_append(&out, "DCL OUT[0], COLOR\n");
        for (int i = 0; i < prog->ntextures; i++) {
            int s = prog->textures[i].slot;
            tsb_append(&out, "DCL SAMP[%d]\n", s);
            tsb_append(&out, "DCL SVIEW[%d], 2D, FLOAT\n", s);
        }
    }
    for (int i = 0; i < prog->nuniforms; i++) {
        int s = prog->uniforms[i].slot;
        int nvec = (g.const_floats[s] + 3) / 4;
        if (nvec > 0) {
            tsb_append(&out, "DCL CONST[%d][0..%d]\n", s, nvec - 1);
        }
    }
    if (g.max_temp > 0) {
        tsb_append(&out, "DCL TEMP[0..%d]\n", g.max_temp - 1);
    }
    for (int i = 0; i < g.nimms; i++) {
        tsb_append(&out, "IMM[%d] FLT32 {%.9g, %.9g, %.9g, %.9g}\n",
                   i, g.imms[i].v[0], g.imms[i].v[1], g.imms[i].v[2], g.imms[i].v[3]);
    }
    if (g.body.data) {
        tsb_append(&out, "%s", g.body.data);
    }
    free(g.body.data);
    return out.data;
}

static void emit_c_string_literal(FILE *out, const char *name, const char *s)
{
    if (!s) {
        fprintf(out, "static const char *const %s = 0;\n", name);
        return;
    }
    fprintf(out, "static const char %s[] =\n", name);
    const char *p = s;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        fprintf(out, "    \"%.*s\\n\"\n", (int)len, p);
        p = nl ? nl + 1 : p + len;
    }
    fprintf(out, ";\n");
}
