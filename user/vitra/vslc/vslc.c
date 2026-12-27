// vslc.c - Vitra Shader Language (.vsl) compiler targeting self-contained C11
// matching Vitra's 2x2 quad SoA shader ABI (vitra_vertex_fn / vitra_fragment_fn).
//
// Usage: vslc <input.vsl> -o <output.c> [--prefix <name>] [--shared]
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- tokens ----

typedef enum {
    TK_EOF = 0,
    TK_IDENT,
    TK_INT,
    TK_FLOAT,
    TK_AT,
    TK_COLON,
    TK_SEMI,
    TK_COMMA,
    TK_DOT,
    TK_LPAREN,
    TK_RPAREN,
    TK_LBRACE,
    TK_RBRACE,
    TK_QUESTION,
    TK_PLUS,
    TK_MINUS,
    TK_STAR,
    TK_SLASH,
    TK_EQ,
    TK_BANG,
    TK_LT,
    TK_GT,
    TK_PLUSEQ,
    TK_MINUSEQ,
    TK_STAREQ,
    TK_SLASHEQ,
    TK_EQEQ,
    TK_NEQ,
    TK_LE,
    TK_GE,
    TK_ANDAND,
    TK_OROR,
    TK_ARROW,
} TokKind;

typedef struct {
    TokKind kind;
    char text[128];
    int line, col;
    long long ival;
    double fval;
} Token;

typedef struct {
    Token *data;
    size_t n, cap, pos;
    const char *filename;
} Lexer;

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "vslc: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

static void tok_push(Lexer *lx, Token t)
{
    if (lx->n == lx->cap) {
        lx->cap = lx->cap ? lx->cap * 2 : 256;
        lx->data = realloc(lx->data, lx->cap * sizeof(Token));
        if (!lx->data) die("out of memory");
    }
    lx->data[lx->n++] = t;
}

static void lex_all(Lexer *lx, const char *src, const char *filename)
{
    memset(lx, 0, sizeof(*lx));
    lx->filename = filename;
    size_t i = 0;
    int line = 1, col = 1;
    while (src[i]) {
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r') { i++; col++; continue; }
        if (c == '\n') { i++; line++; col = 1; continue; }
        if (c == '/' && src[i + 1] == '/') {
            i += 2;
            while (src[i] && src[i] != '\n') i++;
            continue;
        }
        if (c == '/' && src[i + 1] == '*') {
            i += 2; col += 2;
            while (src[i] && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') { line++; col = 1; } else col++;
                i++;
            }
            if (!src[i]) die("%s:%d:%d: unterminated block comment", filename, line, col);
            i += 2; col += 2;
            continue;
        }
        Token t;
        memset(&t, 0, sizeof(t));
        t.line = line; t.col = col;
        if (isalpha((unsigned char)c) || c == '_') {
            size_t len = 0;
            while (isalnum((unsigned char)src[i]) || src[i] == '_') {
                if (len + 1 < sizeof(t.text)) t.text[len++] = src[i];
                i++; col++;
            }
            t.text[len] = '\0';
            t.kind = TK_IDENT;
            tok_push(lx, t);
            continue;
        }
        if (isdigit((unsigned char)c) || (c == '.' && isdigit((unsigned char)src[i + 1]))) {
            size_t start = i;
            bool is_float = false;
            while (isdigit((unsigned char)src[i])) { i++; col++; }
            if (src[i] == '.') {
                is_float = true; i++; col++;
                while (isdigit((unsigned char)src[i])) { i++; col++; }
            }
            if (src[i] == 'e' || src[i] == 'E') {
                is_float = true; i++; col++;
                if (src[i] == '+' || src[i] == '-') { i++; col++; }
                if (!isdigit((unsigned char)src[i]))
                    die("%s:%d:%d: invalid float exponent", filename, line, col);
                while (isdigit((unsigned char)src[i])) { i++; col++; }
            }
            size_t len = i - start;
            if (len >= sizeof(t.text)) len = sizeof(t.text) - 1;
            memcpy(t.text, src + start, len);
            t.text[len] = '\0';
            if (is_float) {
                t.kind = TK_FLOAT;
                t.fval = strtod(t.text, NULL);
            } else {
                t.kind = TK_INT;
                t.ival = strtoll(t.text, NULL, 10);
            }
            tok_push(lx, t);
            continue;
        }
        char n = src[i + 1];
        if (c == '+' && n == '=') { t.kind = TK_PLUSEQ; i += 2; col += 2; }
        else if (c == '-' && n == '=') { t.kind = TK_MINUSEQ; i += 2; col += 2; }
        else if (c == '*' && n == '=') { t.kind = TK_STAREQ; i += 2; col += 2; }
        else if (c == '/' && n == '=') { t.kind = TK_SLASHEQ; i += 2; col += 2; }
        else if (c == '=' && n == '=') { t.kind = TK_EQEQ; i += 2; col += 2; }
        else if (c == '!' && n == '=') { t.kind = TK_NEQ; i += 2; col += 2; }
        else if (c == '<' && n == '=') { t.kind = TK_LE; i += 2; col += 2; }
        else if (c == '>' && n == '=') { t.kind = TK_GE; i += 2; col += 2; }
        else if (c == '&' && n == '&') { t.kind = TK_ANDAND; i += 2; col += 2; }
        else if (c == '|' && n == '|') { t.kind = TK_OROR; i += 2; col += 2; }
        else if (c == '-' && n == '>') { t.kind = TK_ARROW; i += 2; col += 2; }
        else {
            i++; col++;
            switch (c) {
            case '@': t.kind = TK_AT; break;
            case ':': t.kind = TK_COLON; break;
            case ';': t.kind = TK_SEMI; break;
            case ',': t.kind = TK_COMMA; break;
            case '.': t.kind = TK_DOT; break;
            case '(': t.kind = TK_LPAREN; break;
            case ')': t.kind = TK_RPAREN; break;
            case '{': t.kind = TK_LBRACE; break;
            case '}': t.kind = TK_RBRACE; break;
            case '?': t.kind = TK_QUESTION; break;
            case '+': t.kind = TK_PLUS; break;
            case '-': t.kind = TK_MINUS; break;
            case '*': t.kind = TK_STAR; break;
            case '/': t.kind = TK_SLASH; break;
            case '=': t.kind = TK_EQ; break;
            case '!': t.kind = TK_BANG; break;
            case '<': t.kind = TK_LT; break;
            case '>': t.kind = TK_GT; break;
            default: die("%s:%d:%d: unexpected character '%c'", filename, t.line, t.col, c);
            }
        }
        tok_push(lx, t);
    }
    Token eof;
    memset(&eof, 0, sizeof(eof));
    eof.kind = TK_EOF; eof.line = line; eof.col = col;
    tok_push(lx, eof);
}

static const Token *peek(const Lexer *lx, int off)
{
    size_t idx = lx->pos + (size_t)off;
    if (idx >= lx->n) return &lx->data[lx->n - 1];
    return &lx->data[idx];
}

static const Token *next_tok(Lexer *lx)
{
    const Token *t = peek(lx, 0);
    if (lx->pos + 1 < lx->n) lx->pos++;
    return t;
}

static bool match_tok(Lexer *lx, TokKind k)
{
    if (peek(lx, 0)->kind == k) { next_tok(lx); return true; }
    return false;
}

static bool is_kw(const Lexer *lx, const char *kw)
{
    const Token *t = peek(lx, 0);
    return t->kind == TK_IDENT && strcmp(t->text, kw) == 0;
}

static bool match_kw(Lexer *lx, const char *kw)
{
    if (is_kw(lx, kw)) { next_tok(lx); return true; }
    return false;
}

static const Token *expect_tok(Lexer *lx, TokKind k, const char *what)
{
    const Token *t = peek(lx, 0);
    if (t->kind != k) die("%s:%d:%d: expected %s", lx->filename, t->line, t->col, what);
    return next_tok(lx);
}

// ---- types & AST ----

typedef enum {
    TY_VOID = 0, TY_F32, TY_I32, TY_U32, TY_BOOL,
    TY_VEC2, TY_VEC3, TY_VEC4, TY_MAT4,
    TY_SAMPLER2D, TY_UNIFORM,
} TypeKind;

typedef struct {
    TypeKind kind;
    int uidx; // for TY_UNIFORM
} Type;

static Type ty_make(TypeKind k) { Type t = {k, -1}; return t; }

static bool ty_is_vec(Type t) { return t.kind >= TY_VEC2 && t.kind <= TY_VEC4; }
static int ty_vec_len(Type t) {
    if (t.kind == TY_F32) return 1;
    if (t.kind == TY_VEC2) return 2;
    if (t.kind == TY_VEC3) return 3;
    if (t.kind == TY_VEC4) return 4;
    return 0;
}
static Type ty_vec_of(int n) {
    if (n == 1) return ty_make(TY_F32);
    if (n == 2) return ty_make(TY_VEC2);
    if (n == 3) return ty_make(TY_VEC3);
    if (n == 4) return ty_make(TY_VEC4);
    die("internal: invalid vector width %d", n);
    return ty_make(TY_VOID);
}

static const char *ty_c(Type t, const char *prefix, const char *uname)
{
    static char buf[256];
    switch (t.kind) {
    case TY_VOID: return "void";
    case TY_F32: return "float";
    case TY_I32: return "int32_t";
    case TY_U32: return "uint32_t";
    case TY_BOOL: return "int";
    case TY_VEC2: return "vsl_v2";
    case TY_VEC3: return "vsl_v3";
    case TY_VEC4: return "vsl_v4";
    case TY_MAT4: return "vsl_m4";
    case TY_SAMPLER2D: return "int";
    case TY_UNIFORM:
        snprintf(buf, sizeof(buf), "%s_u_%s", prefix, uname);
        return buf;
    }
    return "void";
}

typedef struct Expr Expr;
typedef struct Stmt Stmt;

typedef enum {
    EX_INT, EX_FLOAT, EX_BOOL, EX_IDENT,
    EX_UNARY, EX_BINARY, EX_TERNARY,
    EX_MEMBER, EX_CALL,
} ExprKind;

struct Expr {
    ExprKind kind;
    int line, col;
    Type type;
    long long ival;
    double fval;
    bool bval;
    char name[128];
    TokKind op;
    Expr *lhs, *rhs, *third;
    Expr **args;
    int nargs;
    int sample_id; // >=0 for pre-evaluated sample() in fragment shader
    bool sample_pre;
};

typedef enum {
    ST_BLOCK, ST_LET, ST_ASSIGN, ST_IF, ST_WHILE, ST_FOR,
    ST_BREAK, ST_CONTINUE, ST_RETURN, ST_DISCARD, ST_EXPR,
} StmtKind;

struct Stmt {
    StmtKind kind;
    int line, col;
    char name[128];
    Type type;
    TokKind op;
    Expr *lhs, *rhs, *cond;
    Stmt *then_s, *else_s, *init_s, *step_s;
    Stmt **body;
    int nbody;
};

typedef struct { char name[128]; Type type; } Field;
typedef struct {
    char name[128];
    int slot;
    Field fields[32];
    int nfields;
} UniformDecl;

typedef struct { char name[128]; int slot; } TextureDecl;
typedef struct { char name[128]; int loc; Type type; } AttrDecl;
typedef struct { char name[128]; int loc; Type type; int offset; int comps; } VaryingDecl;

typedef enum { FN_HELPER = 0, FN_VERTEX, FN_FRAGMENT } FnStage;

typedef struct {
    char name[128];
    FnStage stage;
    Field params[16];
    int nparams;
    Type ret;
    Stmt *body;
} FuncDecl;

typedef struct {
    UniformDecl uniforms[4];
    int nuniforms;
    TextureDecl textures[8];
    int ntextures;
    AttrDecl attrs[8];
    int nattrs;
    VaryingDecl varyings[16];
    int nvaryings_decl;
    int total_varying_floats;
    FuncDecl funcs[64];
    int nfuncs;
    int vs_idx, fs_idx;
    bool uses_discard;
    Expr *samples[64];
    int nsamples;
} Program;

static void *xcalloc(size_t n, size_t s)
{
    void *p = calloc(n, s);
    if (!p) die("out of memory");
    return p;
}

static Expr *new_expr(ExprKind k, const Token *t)
{
    Expr *e = xcalloc(1, sizeof(Expr));
    e->kind = k; e->line = t->line; e->col = t->col; e->sample_id = -1;
    return e;
}

static Stmt *new_stmt(StmtKind k, const Token *t)
{
    Stmt *s = xcalloc(1, sizeof(Stmt));
    s->kind = k; s->line = t->line; s->col = t->col;
    return s;
}

// ---- parser ----

static Type parse_type(Lexer *lx, const Program *prog)
{
    const Token *t = expect_tok(lx, TK_IDENT, "type name");
    if (!strcmp(t->text, "void")) return ty_make(TY_VOID);
    if (!strcmp(t->text, "f32")) return ty_make(TY_F32);
    if (!strcmp(t->text, "i32")) return ty_make(TY_I32);
    if (!strcmp(t->text, "u32")) return ty_make(TY_U32);
    if (!strcmp(t->text, "bool")) return ty_make(TY_BOOL);
    if (!strcmp(t->text, "vec2")) return ty_make(TY_VEC2);
    if (!strcmp(t->text, "vec3")) return ty_make(TY_VEC3);
    if (!strcmp(t->text, "vec4")) return ty_make(TY_VEC4);
    if (!strcmp(t->text, "mat4")) return ty_make(TY_MAT4);
    if (!strcmp(t->text, "sampler2D")) return ty_make(TY_SAMPLER2D);
    for (int i = 0; i < prog->nuniforms; i++) {
        if (!strcmp(t->text, prog->uniforms[i].name)) {
            Type ty = {TY_UNIFORM, i};
            return ty;
        }
    }
    die("%s:%d:%d: unknown type '%s'", lx->filename, t->line, t->col, t->text);
    return ty_make(TY_VOID);
}

static Expr *parse_expr(Lexer *lx);

static Expr *parse_primary(Lexer *lx)
{
    const Token *t = peek(lx, 0);
    if (t->kind == TK_INT) {
        next_tok(lx);
        Expr *e = new_expr(EX_INT, t); e->ival = t->ival; return e;
    }
    if (t->kind == TK_FLOAT) {
        next_tok(lx);
        Expr *e = new_expr(EX_FLOAT, t); e->fval = t->fval; return e;
    }
    if (match_kw(lx, "true")) { Expr *e = new_expr(EX_BOOL, t); e->bval = true; return e; }
    if (match_kw(lx, "false")) { Expr *e = new_expr(EX_BOOL, t); e->bval = false; return e; }
    if (match_tok(lx, TK_LPAREN)) {
        Expr *e = parse_expr(lx);
        expect_tok(lx, TK_RPAREN, "')'");
        return e;
    }
    if (t->kind == TK_IDENT) {
        next_tok(lx);
        Expr *e = new_expr(EX_IDENT, t);
        snprintf(e->name, sizeof(e->name), "%s", t->text);
        return e;
    }
    die("%s:%d:%d: expected expression", lx->filename, t->line, t->col);
    return NULL;
}

static Expr *parse_postfix(Lexer *lx)
{
    Expr *e = parse_primary(lx);
    for (;;) {
        if (match_tok(lx, TK_LPAREN)) {
            Expr *c = new_expr(EX_CALL, peek(lx, -1));
            if (e->kind != EX_IDENT) die("%s:%d:%d: call target must be an identifier", lx->filename, e->line, e->col);
            snprintf(c->name, sizeof(c->name), "%s", e->name);
            int cap = 4;
            c->args = xcalloc((size_t)cap, sizeof(Expr *));
            if (!match_tok(lx, TK_RPAREN)) {
                do {
                    if (c->nargs == cap) {
                        cap *= 2;
                        c->args = realloc(c->args, (size_t)cap * sizeof(Expr *));
                    }
                    c->args[c->nargs++] = parse_expr(lx);
                } while (match_tok(lx, TK_COMMA));
                expect_tok(lx, TK_RPAREN, "')'");
            }
            e = c;
        } else if (match_tok(lx, TK_DOT)) {
            const Token *f = expect_tok(lx, TK_IDENT, "field or swizzle name");
            Expr *m = new_expr(EX_MEMBER, f);
            m->lhs = e;
            snprintf(m->name, sizeof(m->name), "%s", f->text);
            e = m;
        } else {
            break;
        }
    }
    return e;
}

static Expr *parse_unary(Lexer *lx)
{
    const Token *t = peek(lx, 0);
    if (match_tok(lx, TK_MINUS) || match_tok(lx, TK_BANG)) {
        Expr *e = new_expr(EX_UNARY, t);
        e->op = t->kind;
        e->lhs = parse_unary(lx);
        return e;
    }
    return parse_postfix(lx);
}

static int prec(TokKind k)
{
    switch (k) {
    case TK_OROR: return 1;
    case TK_ANDAND: return 2;
    case TK_EQEQ: case TK_NEQ: return 3;
    case TK_LT: case TK_LE: case TK_GT: case TK_GE: return 4;
    case TK_PLUS: case TK_MINUS: return 5;
    case TK_STAR: case TK_SLASH: return 6;
    default: return 0;
    }
}

static Expr *parse_bin(Lexer *lx, int min_p)
{
    Expr *lhs = parse_unary(lx);
    for (;;) {
        const Token *t = peek(lx, 0);
        int p = prec(t->kind);
        if (p < min_p || p == 0) break;
        next_tok(lx);
        Expr *rhs = parse_bin(lx, p + 1);
        Expr *b = new_expr(EX_BINARY, t);
        b->op = t->kind; b->lhs = lhs; b->rhs = rhs;
        lhs = b;
    }
    return lhs;
}

static Expr *parse_expr(Lexer *lx)
{
    Expr *c = parse_bin(lx, 1);
    if (match_tok(lx, TK_QUESTION)) {
        Expr *t = new_expr(EX_TERNARY, peek(lx, -1));
        t->lhs = c;
        t->rhs = parse_expr(lx);
        expect_tok(lx, TK_COLON, "':'");
        t->third = parse_expr(lx);
        return t;
    }
    return c;
}

static Stmt *parse_stmt(Lexer *lx, const Program *prog);

static Stmt *parse_block(Lexer *lx, const Program *prog)
{
    const Token *lb = expect_tok(lx, TK_LBRACE, "'{'");
    Stmt *b = new_stmt(ST_BLOCK, lb);
    int cap = 8;
    b->body = xcalloc((size_t)cap, sizeof(Stmt *));
    while (!match_tok(lx, TK_RBRACE)) {
        if (peek(lx, 0)->kind == TK_EOF) die("%s:%d:%d: unexpected EOF in block", lx->filename, lb->line, lb->col);
        if (b->nbody == cap) {
            cap *= 2;
            b->body = realloc(b->body, (size_t)cap * sizeof(Stmt *));
        }
        b->body[b->nbody++] = parse_stmt(lx, prog);
    }
    return b;
}

static Stmt *parse_assign_or_expr(Lexer *lx, bool need_semi)
{
    const Token *t = peek(lx, 0);
    Expr *lhs = parse_expr(lx);
    TokKind k = peek(lx, 0)->kind;
    if (k == TK_EQ || k == TK_PLUSEQ || k == TK_MINUSEQ || k == TK_STAREQ || k == TK_SLASHEQ) {
        next_tok(lx);
        Stmt *s = new_stmt(ST_ASSIGN, t);
        s->op = k;
        s->lhs = lhs;
        s->rhs = parse_expr(lx);
        if (need_semi) expect_tok(lx, TK_SEMI, "';'");
        return s;
    }
    Stmt *s = new_stmt(ST_EXPR, t);
    s->lhs = lhs;
    if (need_semi) expect_tok(lx, TK_SEMI, "';'");
    return s;
}

static Stmt *parse_let(Lexer *lx, const Program *prog, bool need_semi)
{
    const Token *t = expect_tok(lx, TK_IDENT, "variable name");
    Stmt *s = new_stmt(ST_LET, t);
    snprintf(s->name, sizeof(s->name), "%s", t->text);
    s->type = ty_make(TY_VOID);
    if (match_tok(lx, TK_COLON)) s->type = parse_type(lx, prog);
    expect_tok(lx, TK_EQ, "'='");
    s->rhs = parse_expr(lx);
    if (need_semi) expect_tok(lx, TK_SEMI, "';'");
    return s;
}

static Stmt *parse_stmt(Lexer *lx, const Program *prog)
{
    const Token *t = peek(lx, 0);
    if (t->kind == TK_LBRACE) return parse_block(lx, prog);
    if (match_kw(lx, "let")) return parse_let(lx, prog, true);
    if (match_kw(lx, "if")) {
        Stmt *s = new_stmt(ST_IF, t);
        expect_tok(lx, TK_LPAREN, "'('");
        s->cond = parse_expr(lx);
        expect_tok(lx, TK_RPAREN, "')'");
        s->then_s = parse_block(lx, prog);
        if (match_kw(lx, "else")) {
            s->else_s = is_kw(lx, "if") ? parse_stmt(lx, prog) : parse_block(lx, prog);
        }
        return s;
    }
    if (match_kw(lx, "while")) {
        Stmt *s = new_stmt(ST_WHILE, t);
        expect_tok(lx, TK_LPAREN, "'('");
        s->cond = parse_expr(lx);
        expect_tok(lx, TK_RPAREN, "')'");
        s->then_s = parse_block(lx, prog);
        return s;
    }
    if (match_kw(lx, "for")) {
        Stmt *s = new_stmt(ST_FOR, t);
        expect_tok(lx, TK_LPAREN, "'('");
        if (!match_tok(lx, TK_SEMI)) {
            s->init_s = match_kw(lx, "let") ? parse_let(lx, prog, true) : parse_assign_or_expr(lx, true);
        }
        if (!match_tok(lx, TK_SEMI)) {
            s->cond = parse_expr(lx);
            expect_tok(lx, TK_SEMI, "';'");
        }
        if (!match_tok(lx, TK_RPAREN)) {
            s->step_s = parse_assign_or_expr(lx, false);
            expect_tok(lx, TK_RPAREN, "')'");
        }
        s->then_s = parse_block(lx, prog);
        return s;
    }
    if (match_kw(lx, "break")) { expect_tok(lx, TK_SEMI, "';'"); return new_stmt(ST_BREAK, t); }
    if (match_kw(lx, "continue")) { expect_tok(lx, TK_SEMI, "';'"); return new_stmt(ST_CONTINUE, t); }
    if (match_kw(lx, "discard")) { expect_tok(lx, TK_SEMI, "';'"); return new_stmt(ST_DISCARD, t); }
    if (match_kw(lx, "return")) {
        Stmt *s = new_stmt(ST_RETURN, t);
        if (!match_tok(lx, TK_SEMI)) {
            s->rhs = parse_expr(lx);
            expect_tok(lx, TK_SEMI, "';'");
        }
        return s;
    }
    return parse_assign_or_expr(lx, true);
}

static void parse_program(Lexer *lx, Program *prog)
{
    memset(prog, 0, sizeof(*prog));
    prog->vs_idx = -1;
    prog->fs_idx = -1;
    while (peek(lx, 0)->kind != TK_EOF) {
        FnStage stage = FN_HELPER;
        if (match_tok(lx, TK_AT)) {
            const Token *a = expect_tok(lx, TK_IDENT, "attribute name");
            if (!strcmp(a->text, "vertex")) stage = FN_VERTEX;
            else if (!strcmp(a->text, "fragment")) stage = FN_FRAGMENT;
            else die("%s:%d:%d: unknown attribute '@%s'", lx->filename, a->line, a->col, a->text);
        }
        if (stage == FN_HELPER && match_kw(lx, "uniform")) {
            if (prog->nuniforms >= 4) die("%s: too many uniform blocks (max 4)", lx->filename);
            UniformDecl *u = &prog->uniforms[prog->nuniforms++];
            const Token *n = expect_tok(lx, TK_IDENT, "uniform block name");
            snprintf(u->name, sizeof(u->name), "%s", n->text);
            expect_tok(lx, TK_COLON, "':'");
            const Token *sl = expect_tok(lx, TK_INT, "uniform slot");
            if (sl->ival < 0 || sl->ival >= 4) die("%s:%d: uniform slot out of range 0..3", lx->filename, sl->line);
            u->slot = (int)sl->ival;
            expect_tok(lx, TK_LBRACE, "'{'");
            while (!match_tok(lx, TK_RBRACE)) {
                if (u->nfields >= 32) die("%s: too many fields in uniform '%s'", lx->filename, u->name);
                const Token *fn = expect_tok(lx, TK_IDENT, "field name");
                expect_tok(lx, TK_COLON, "':'");
                Type ft = parse_type(lx, prog);
                expect_tok(lx, TK_SEMI, "';'");
                snprintf(u->fields[u->nfields].name, 128, "%s", fn->text);
                u->fields[u->nfields].type = ft;
                u->nfields++;
            }
            continue;
        }
        if (stage == FN_HELPER && match_kw(lx, "texture")) {
            if (prog->ntextures >= 8) die("%s: too many textures (max 8)", lx->filename);
            TextureDecl *tx = &prog->textures[prog->ntextures++];
            const Token *n = expect_tok(lx, TK_IDENT, "texture name");
            snprintf(tx->name, sizeof(tx->name), "%s", n->text);
            expect_tok(lx, TK_COLON, "':'");
            const Token *sl = expect_tok(lx, TK_INT, "texture slot");
            if (sl->ival < 0 || sl->ival >= 8) die("%s:%d: texture slot out of range 0..7", lx->filename, sl->line);
            tx->slot = (int)sl->ival;
            expect_tok(lx, TK_SEMI, "';'");
            continue;
        }
        if (stage == FN_HELPER && match_kw(lx, "in")) {
            if (prog->nattrs >= 8) die("%s: too many vertex attributes (max 8)", lx->filename);
            AttrDecl *at = &prog->attrs[prog->nattrs++];
            const Token *loc = expect_tok(lx, TK_INT, "attribute location");
            if (loc->ival < 0 || loc->ival >= 8) die("%s:%d: attribute location out of range 0..7", lx->filename, loc->line);
            at->loc = (int)loc->ival;
            const Token *n = expect_tok(lx, TK_IDENT, "attribute name");
            snprintf(at->name, sizeof(at->name), "%s", n->text);
            expect_tok(lx, TK_COLON, "':'");
            at->type = parse_type(lx, prog);
            if (ty_vec_len(at->type) == 0) die("%s:%d: attribute '%s' must be scalar f32 or vec2..4", lx->filename, n->line, at->name);
            expect_tok(lx, TK_SEMI, "';'");
            continue;
        }
        if (stage == FN_HELPER && match_kw(lx, "varying")) {
            if (prog->nvaryings_decl >= 16) die("%s: too many varyings (max 16)", lx->filename);
            VaryingDecl *v = &prog->varyings[prog->nvaryings_decl++];
            const Token *loc = expect_tok(lx, TK_INT, "varying location");
            const Token *n = expect_tok(lx, TK_IDENT, "varying name");
            if (loc->ival < 0 || loc->ival >= 16) die("%s:%d: varying location out of range 0..15", lx->filename, loc->line);
            v->loc = (int)loc->ival;
            snprintf(v->name, sizeof(v->name), "%s", n->text);
            expect_tok(lx, TK_COLON, "':'");
            v->type = parse_type(lx, prog);
            v->comps = ty_vec_len(v->type);
            if (v->comps == 0) die("%s:%d: varying '%s' must be f32 or vec2..4", lx->filename, n->line, v->name);
            expect_tok(lx, TK_SEMI, "';'");
            continue;
        }
        if (match_kw(lx, "func")) {
            if (prog->nfuncs >= 64) die("%s: too many functions", lx->filename);
            int idx = prog->nfuncs++;
            FuncDecl *fn = &prog->funcs[idx];
            fn->stage = stage;
            const Token *n = expect_tok(lx, TK_IDENT, "function name");
            snprintf(fn->name, sizeof(fn->name), "%s", n->text);
            expect_tok(lx, TK_LPAREN, "'('");
            if (!match_tok(lx, TK_RPAREN)) {
                do {
                    if (fn->nparams >= 16) die("%s:%d: too many parameters", lx->filename, n->line);
                    const Token *pn = expect_tok(lx, TK_IDENT, "parameter name");
                    expect_tok(lx, TK_COLON, "':'");
                    Type pt = parse_type(lx, prog);
                    snprintf(fn->params[fn->nparams].name, 128, "%s", pn->text);
                    fn->params[fn->nparams].type = pt;
                    fn->nparams++;
                } while (match_tok(lx, TK_COMMA));
                expect_tok(lx, TK_RPAREN, "')'");
            }
            fn->ret = ty_make(TY_VOID);
            if (match_tok(lx, TK_ARROW)) fn->ret = parse_type(lx, prog);
            fn->body = parse_block(lx, prog);
            if (stage == FN_VERTEX) {
                if (prog->vs_idx >= 0) die("%s:%d: duplicate @vertex function", lx->filename, n->line);
                prog->vs_idx = idx;
            } else if (stage == FN_FRAGMENT) {
                if (prog->fs_idx >= 0) die("%s:%d: duplicate @fragment function", lx->filename, n->line);
                prog->fs_idx = idx;
            }
            continue;
        }
        die("%s:%d:%d: unexpected top-level token '%s'", lx->filename, peek(lx, 0)->line, peek(lx, 0)->col, peek(lx, 0)->text);
    }
    if (prog->vs_idx < 0 || prog->fs_idx < 0)
        die("%s: shader must define both @vertex and @fragment functions", lx->filename);

    // Assign varying float offsets ordered by location.
    for (int i = 0; i < prog->nvaryings_decl; i++) {
        for (int j = i + 1; j < prog->nvaryings_decl; j++) {
            if (prog->varyings[j].loc < prog->varyings[i].loc) {
                VaryingDecl tmp = prog->varyings[i];
                prog->varyings[i] = prog->varyings[j];
                prog->varyings[j] = tmp;
            }
        }
    }
    int off = 0;
    for (int i = 0; i < prog->nvaryings_decl; i++) {
        prog->varyings[i].offset = off;
        off += prog->varyings[i].comps;
    }
    if (off > 16) die("%s: total varying floats (%d) exceed VITRA_MAX_VARYINGS (16)", lx->filename, off);
    prog->total_varying_floats = off;
}

// ---- semantic analysis ----

typedef struct { char name[128]; Type type; } Sym;
typedef struct {
    Sym syms[256];
    int nsyms;
    FnStage stage;
    const char *filename;
} Sema;

static void sema_push(Sema *s, const char *name, Type t)
{
    if (s->nsyms >= 256) die("%s: too many local symbols", s->filename);
    snprintf(s->syms[s->nsyms].name, 128, "%s", name);
    s->syms[s->nsyms].type = t;
    s->nsyms++;
}

static bool lookup_sym(const Program *prog, const Sema *s, const char *name, Type *out)
{
    for (int i = s->nsyms - 1; i >= 0; i--) {
        if (!strcmp(s->syms[i].name, name)) { *out = s->syms[i].type; return true; }
    }
    for (int i = 0; i < prog->nuniforms; i++) {
        if (!strcmp(prog->uniforms[i].name, name)) { out->kind = TY_UNIFORM; out->uidx = i; return true; }
    }
    for (int i = 0; i < prog->ntextures; i++) {
        if (!strcmp(prog->textures[i].name, name)) { *out = ty_make(TY_SAMPLER2D); return true; }
    }
    if (s->stage == FN_VERTEX) {
        for (int i = 0; i < prog->nattrs; i++) {
            if (!strcmp(prog->attrs[i].name, name)) { *out = prog->attrs[i].type; return true; }
        }
        if (!strcmp(name, "vertex_index") || !strcmp(name, "instance_index")) {
            *out = ty_make(TY_U32); return true;
        }
    }
    if (s->stage == FN_FRAGMENT) {
        if (!strcmp(name, "frag_coord")) { *out = ty_make(TY_VEC3); return true; }
        if (!strcmp(name, "front_facing")) { *out = ty_make(TY_BOOL); return true; }
    }
    for (int i = 0; i < prog->nvaryings_decl; i++) {
        if (!strcmp(prog->varyings[i].name, name)) { *out = prog->varyings[i].type; return true; }
    }
    return false;
}

static int swizzle_idx(char c)
{
    switch (c) {
    case 'x': case 'r': return 0;
    case 'y': case 'g': return 1;
    case 'z': case 'b': return 2;
    case 'w': case 'a': return 3;
    default: return -1;
    }
}

static bool expr_has_local(const Program *prog, const Sema *s, const Expr *e, int nbase)
{
    if (!e) return false;
    if (e->kind == EX_IDENT) {
        for (int i = s->nsyms - 1; i >= nbase; i--) {
            if (!strcmp(s->syms[i].name, e->name)) return true;
        }
        return false;
    }
    if (expr_has_local(prog, s, e->lhs, nbase) ||
        expr_has_local(prog, s, e->rhs, nbase) ||
        expr_has_local(prog, s, e->third, nbase)) return true;
    for (int i = 0; i < e->nargs; i++) if (expr_has_local(prog, s, e->args[i], nbase)) return true;
    return false;
}

static Type check_expr(Program *prog, Sema *s, Expr *e, int nbase)
{
    switch (e->kind) {
    case EX_INT: e->type = ty_make(TY_I32); return e->type;
    case EX_FLOAT: e->type = ty_make(TY_F32); return e->type;
    case EX_BOOL: e->type = ty_make(TY_BOOL); return e->type;
    case EX_IDENT: {
        Type t;
        if (!lookup_sym(prog, s, e->name, &t))
            die("%s:%d:%d: unknown identifier '%s'", s->filename, e->line, e->col, e->name);
        e->type = t;
        return t;
    }
    case EX_UNARY: {
        Type t = check_expr(prog, s, e->lhs, nbase);
        e->type = (e->op == TK_BANG) ? ty_make(TY_BOOL) : t;
        return e->type;
    }
    case EX_BINARY: {
        Type a = check_expr(prog, s, e->lhs, nbase);
        Type b = check_expr(prog, s, e->rhs, nbase);
        if (e->op == TK_LT || e->op == TK_LE || e->op == TK_GT || e->op == TK_GE ||
            e->op == TK_EQEQ || e->op == TK_NEQ || e->op == TK_ANDAND || e->op == TK_OROR) {
            e->type = ty_make(TY_BOOL);
        } else if (e->op == TK_STAR && a.kind == TY_MAT4 && b.kind == TY_VEC4) {
            e->type = ty_make(TY_VEC4);
        } else if (e->op == TK_STAR && a.kind == TY_MAT4 && b.kind == TY_MAT4) {
            e->type = ty_make(TY_MAT4);
        } else if (ty_is_vec(a)) {
            e->type = a;
        } else if (ty_is_vec(b)) {
            e->type = b;
        } else if (a.kind == TY_F32 || b.kind == TY_F32) {
            e->type = ty_make(TY_F32);
        } else {
            e->type = a;
        }
        return e->type;
    }
    case EX_TERNARY: {
        check_expr(prog, s, e->lhs, nbase);
        Type rt = check_expr(prog, s, e->rhs, nbase);
        check_expr(prog, s, e->third, nbase);
        e->type = rt;
        return e->type;
    }
    case EX_MEMBER: {
        Type lt = check_expr(prog, s, e->lhs, nbase);
        if (lt.kind == TY_UNIFORM) {
            const UniformDecl *u = &prog->uniforms[lt.uidx];
            for (int i = 0; i < u->nfields; i++) {
                if (!strcmp(u->fields[i].name, e->name)) {
                    e->type = u->fields[i].type;
                    return e->type;
                }
            }
            die("%s:%d:%d: uniform '%s' has no field '%s'", s->filename, e->line, e->col, u->name, e->name);
        }
        int vlen = ty_vec_len(lt);
        if (vlen >= 2) {
            int slen = (int)strlen(e->name);
            if (slen < 1 || slen > 4)
                die("%s:%d:%d: invalid swizzle '.%s'", s->filename, e->line, e->col, e->name);
            for (int i = 0; i < slen; i++) {
                int idx = swizzle_idx(e->name[i]);
                if (idx < 0 || idx >= vlen)
                    die("%s:%d:%d: invalid swizzle component '%c'", s->filename, e->line, e->col, e->name[i]);
            }
            e->type = ty_vec_of(slen);
            return e->type;
        }
        die("%s:%d:%d: invalid member access '.%s'", s->filename, e->line, e->col, e->name);
        return ty_make(TY_VOID);
    }
    case EX_CALL: {
        for (int i = 0; i < e->nargs; i++) check_expr(prog, s, e->args[i], nbase);
        if (!strcmp(e->name, "vec2")) { e->type = ty_make(TY_VEC2); return e->type; }
        if (!strcmp(e->name, "vec3")) { e->type = ty_make(TY_VEC3); return e->type; }
        if (!strcmp(e->name, "vec4")) { e->type = ty_make(TY_VEC4); return e->type; }
        if (!strcmp(e->name, "f32")) { e->type = ty_make(TY_F32); return e->type; }
        if (!strcmp(e->name, "i32")) { e->type = ty_make(TY_I32); return e->type; }
        if (!strcmp(e->name, "u32")) { e->type = ty_make(TY_U32); return e->type; }
        if (!strcmp(e->name, "sample")) {
            if (s->stage != FN_FRAGMENT) die("%s:%d: sample() is only valid in @fragment", s->filename, e->line);
            if (e->nargs != 2) die("%s:%d: sample() expects 2 arguments", s->filename, e->line);
            e->type = ty_make(TY_VEC4);
            if (!expr_has_local(prog, s, e->args[1], nbase) && prog->nsamples < 64) {
                e->sample_id = prog->nsamples;
                e->sample_pre = true;
                prog->samples[prog->nsamples++] = e;
            }
            return e->type;
        }
        if (!strcmp(e->name, "dot") || !strcmp(e->name, "length") || !strcmp(e->name, "pow") ||
            !strcmp(e->name, "sqrt") || !strcmp(e->name, "sin") || !strcmp(e->name, "cos") ||
            !strcmp(e->name, "floor") || !strcmp(e->name, "fract") || !strcmp(e->name, "smoothstep")) {
            e->type = ty_make(TY_F32); return e->type;
        }
        if (!strcmp(e->name, "cross")) { e->type = ty_make(TY_VEC3); return e->type; }
        if (!strcmp(e->name, "normalize") || !strcmp(e->name, "clamp") || !strcmp(e->name, "mix") ||
            !strcmp(e->name, "max") || !strcmp(e->name, "min") || !strcmp(e->name, "abs") ||
            !strcmp(e->name, "reflect")) {
            e->type = e->nargs > 0 ? e->args[0]->type : ty_make(TY_F32);
            return e->type;
        }
        for (int i = 0; i < prog->nfuncs; i++) {
            if (!strcmp(prog->funcs[i].name, e->name)) {
                if (e->nargs != prog->funcs[i].nparams) {
                    die("%s:%d:%d: '%s' takes %d argument(s), given %d", s->filename, e->line, e->col, e->name,
                        prog->funcs[i].nparams, e->nargs);
                }
                e->type = prog->funcs[i].ret;
                return e->type;
            }
        }
        die("%s:%d:%d: unknown function '%s'", s->filename, e->line, e->col, e->name);
        return ty_make(TY_VOID);
    }
    }
    return ty_make(TY_VOID);
}

static void check_stmt(Program *prog, Sema *s, Stmt *st, int nbase)
{
    switch (st->kind) {
    case ST_BLOCK: {
        int saved = s->nsyms;
        for (int i = 0; i < st->nbody; i++) check_stmt(prog, s, st->body[i], nbase);
        s->nsyms = saved;
        break;
    }
    case ST_LET: {
        Type rt = check_expr(prog, s, st->rhs, nbase);
        if (st->type.kind == TY_VOID) st->type = rt;
        sema_push(s, st->name, st->type);
        break;
    }
    case ST_ASSIGN:
        check_expr(prog, s, st->lhs, nbase);
        check_expr(prog, s, st->rhs, nbase);
        break;
    case ST_IF:
        check_expr(prog, s, st->cond, nbase);
        check_stmt(prog, s, st->then_s, nbase);
        if (st->else_s) check_stmt(prog, s, st->else_s, nbase);
        break;
    case ST_WHILE:
        check_expr(prog, s, st->cond, nbase);
        check_stmt(prog, s, st->then_s, nbase);
        break;
    case ST_FOR: {
        int saved = s->nsyms;
        if (st->init_s) check_stmt(prog, s, st->init_s, nbase);
        if (st->cond) check_expr(prog, s, st->cond, nbase);
        if (st->step_s) check_stmt(prog, s, st->step_s, nbase);
        check_stmt(prog, s, st->then_s, nbase);
        s->nsyms = saved;
        break;
    }
    case ST_RETURN:
        if (st->rhs) check_expr(prog, s, st->rhs, nbase);
        break;
    case ST_DISCARD:
        if (s->stage != FN_FRAGMENT) die("%s:%d: discard is only valid in @fragment", s->filename, st->line);
        prog->uses_discard = true;
        break;
    case ST_EXPR:
        check_expr(prog, s, st->lhs, nbase);
        break;
    case ST_BREAK: case ST_CONTINUE:
        break;
    }
}

static void check_program(Program *prog, const char *filename)
{
    for (int i = 0; i < prog->nfuncs; i++) {
        FuncDecl *fn = &prog->funcs[i];
        Sema s;
        memset(&s, 0, sizeof(s));
        s.stage = fn->stage;
        s.filename = filename;
        for (int p = 0; p < fn->nparams; p++) sema_push(&s, fn->params[p].name, fn->params[p].type);
        check_stmt(prog, &s, fn->body, 0);
    }
}

// ---- codegen ----

static const char *VSL_RUNTIME_HDR =
"#ifndef VSL_RT_H\n"
"#define VSL_RT_H\n"
"#include <math.h>\n"
"#include <stdint.h>\n"
"#define VSL_FN static inline __attribute__((unused))\n"
"typedef struct { float x, y; } vsl_v2;\n"
"typedef struct { float x, y, z; } vsl_v3;\n"
"typedef struct { float x, y, z, w; } vsl_v4;\n"
"typedef struct { float m[16]; } vsl_m4;\n"
"VSL_FN vsl_v2 vsl_mk2(float x, float y) { return (vsl_v2){x, y}; }\n"
"VSL_FN vsl_v3 vsl_mk3(float x, float y, float z) { return (vsl_v3){x, y, z}; }\n"
"VSL_FN vsl_v4 vsl_mk4(float x, float y, float z, float w) { return (vsl_v4){x, y, z, w}; }\n"
"VSL_FN vsl_v2 vsl_add2(vsl_v2 a, vsl_v2 b) { return (vsl_v2){a.x+b.x, a.y+b.y}; }\n"
"VSL_FN vsl_v3 vsl_add3(vsl_v3 a, vsl_v3 b) { return (vsl_v3){a.x+b.x, a.y+b.y, a.z+b.z}; }\n"
"VSL_FN vsl_v4 vsl_add4(vsl_v4 a, vsl_v4 b) { return (vsl_v4){a.x+b.x, a.y+b.y, a.z+b.z, a.w+b.w}; }\n"
"VSL_FN vsl_v2 vsl_sub2(vsl_v2 a, vsl_v2 b) { return (vsl_v2){a.x-b.x, a.y-b.y}; }\n"
"VSL_FN vsl_v3 vsl_sub3(vsl_v3 a, vsl_v3 b) { return (vsl_v3){a.x-b.x, a.y-b.y, a.z-b.z}; }\n"
"VSL_FN vsl_v4 vsl_sub4(vsl_v4 a, vsl_v4 b) { return (vsl_v4){a.x-b.x, a.y-b.y, a.z-b.z, a.w-b.w}; }\n"
"VSL_FN vsl_v2 vsl_mul2(vsl_v2 a, vsl_v2 b) { return (vsl_v2){a.x*b.x, a.y*b.y}; }\n"
"VSL_FN vsl_v3 vsl_mul3(vsl_v3 a, vsl_v3 b) { return (vsl_v3){a.x*b.x, a.y*b.y, a.z*b.z}; }\n"
"VSL_FN vsl_v4 vsl_mul4(vsl_v4 a, vsl_v4 b) { return (vsl_v4){a.x*b.x, a.y*b.y, a.z*b.z, a.w*b.w}; }\n"
"VSL_FN vsl_v2 vsl_div2(vsl_v2 a, vsl_v2 b) { return (vsl_v2){a.x/b.x, a.y/b.y}; }\n"
"VSL_FN vsl_v3 vsl_div3(vsl_v3 a, vsl_v3 b) { return (vsl_v3){a.x/b.x, a.y/b.y, a.z/b.z}; }\n"
"VSL_FN vsl_v4 vsl_div4(vsl_v4 a, vsl_v4 b) { return (vsl_v4){a.x/b.x, a.y/b.y, a.z/b.z, a.w/b.w}; }\n"
"VSL_FN vsl_v2 vsl_neg2(vsl_v2 a) { return (vsl_v2){-a.x, -a.y}; }\n"
"VSL_FN vsl_v3 vsl_neg3(vsl_v3 a) { return (vsl_v3){-a.x, -a.y, -a.z}; }\n"
"VSL_FN vsl_v4 vsl_neg4(vsl_v4 a) { return (vsl_v4){-a.x, -a.y, -a.z, -a.w}; }\n"
"VSL_FN vsl_v2 vsl_splat2(float s) { return (vsl_v2){s, s}; }\n"
"VSL_FN vsl_v3 vsl_splat3(float s) { return (vsl_v3){s, s, s}; }\n"
"VSL_FN vsl_v4 vsl_splat4(float s) { return (vsl_v4){s, s, s, s}; }\n"
"VSL_FN vsl_v4 vsl_mul_m4v4(vsl_m4 M, vsl_v4 v) {\n"
"    const float *m = M.m;\n"
"    return (vsl_v4){\n"
"        m[0]*v.x + m[4]*v.y + m[8]*v.z  + m[12]*v.w,\n"
"        m[1]*v.x + m[5]*v.y + m[9]*v.z  + m[13]*v.w,\n"
"        m[2]*v.x + m[6]*v.y + m[10]*v.z + m[14]*v.w,\n"
"        m[3]*v.x + m[7]*v.y + m[11]*v.z + m[15]*v.w,\n"
"    };\n"
"}\n"
"VSL_FN vsl_m4 vsl_mul_m4m4(vsl_m4 A, vsl_m4 B) {\n"
"    vsl_m4 R;\n"
"    for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++)\n"
"        R.m[c*4+r] = A.m[r]*B.m[c*4] + A.m[4+r]*B.m[c*4+1] + A.m[8+r]*B.m[c*4+2] + A.m[12+r]*B.m[c*4+3];\n"
"    return R;\n"
"}\n"
"VSL_FN float vsl_dot2(vsl_v2 a, vsl_v2 b) { return a.x*b.x + a.y*b.y; }\n"
"VSL_FN float vsl_dot3(vsl_v3 a, vsl_v3 b) { return a.x*b.x + a.y*b.y + a.z*b.z; }\n"
"VSL_FN float vsl_dot4(vsl_v4 a, vsl_v4 b) { return a.x*b.x + a.y*b.y + a.z*b.z + a.w*b.w; }\n"
"VSL_FN vsl_v3 vsl_cross(vsl_v3 a, vsl_v3 b) {\n"
"    return (vsl_v3){a.y*b.z - a.z*b.y, a.z*b.x - a.x*b.z, a.x*b.y - a.y*b.x};\n"
"}\n"
"VSL_FN float vsl_len2(vsl_v2 a) { return sqrtf(vsl_dot2(a, a)); }\n"
"VSL_FN float vsl_len3(vsl_v3 a) { return sqrtf(vsl_dot3(a, a)); }\n"
"VSL_FN float vsl_len4(vsl_v4 a) { return sqrtf(vsl_dot4(a, a)); }\n"
"VSL_FN vsl_v2 vsl_norm2(vsl_v2 a) { float l = vsl_len2(a); return l > 0.0f ? (vsl_v2){a.x/l, a.y/l} : a; }\n"
"VSL_FN vsl_v3 vsl_norm3(vsl_v3 a) { float l = vsl_len3(a); return l > 0.0f ? (vsl_v3){a.x/l, a.y/l, a.z/l} : a; }\n"
"VSL_FN vsl_v4 vsl_norm4(vsl_v4 a) { float l = vsl_len4(a); return l > 0.0f ? (vsl_v4){a.x/l, a.y/l, a.z/l, a.w/l} : a; }\n"
"VSL_FN float vsl_clamp1(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }\n"
"VSL_FN vsl_v2 vsl_clamp2(vsl_v2 x, vsl_v2 lo, vsl_v2 hi) { return (vsl_v2){vsl_clamp1(x.x,lo.x,hi.x), vsl_clamp1(x.y,lo.y,hi.y)}; }\n"
"VSL_FN vsl_v3 vsl_clamp3(vsl_v3 x, vsl_v3 lo, vsl_v3 hi) { return (vsl_v3){vsl_clamp1(x.x,lo.x,hi.x), vsl_clamp1(x.y,lo.y,hi.y), vsl_clamp1(x.z,lo.z,hi.z)}; }\n"
"VSL_FN vsl_v4 vsl_clamp4(vsl_v4 x, vsl_v4 lo, vsl_v4 hi) { return (vsl_v4){vsl_clamp1(x.x,lo.x,hi.x), vsl_clamp1(x.y,lo.y,hi.y), vsl_clamp1(x.z,lo.z,hi.z), vsl_clamp1(x.w,lo.w,hi.w)}; }\n"
"VSL_FN float vsl_mix1(float a, float b, float t) { return a + (b - a) * t; }\n"
"VSL_FN vsl_v2 vsl_mix2(vsl_v2 a, vsl_v2 b, float t) { return (vsl_v2){vsl_mix1(a.x,b.x,t), vsl_mix1(a.y,b.y,t)}; }\n"
"VSL_FN vsl_v3 vsl_mix3(vsl_v3 a, vsl_v3 b, float t) { return (vsl_v3){vsl_mix1(a.x,b.x,t), vsl_mix1(a.y,b.y,t), vsl_mix1(a.z,b.z,t)}; }\n"
"VSL_FN vsl_v4 vsl_mix4(vsl_v4 a, vsl_v4 b, float t) { return (vsl_v4){vsl_mix1(a.x,b.x,t), vsl_mix1(a.y,b.y,t), vsl_mix1(a.z,b.z,t), vsl_mix1(a.w,b.w,t)}; }\n"
"VSL_FN float vsl_max1(float a, float b) { return a > b ? a : b; }\n"
"VSL_FN float vsl_min1(float a, float b) { return a < b ? a : b; }\n"
"VSL_FN vsl_v3 vsl_max3(vsl_v3 a, vsl_v3 b) { return (vsl_v3){vsl_max1(a.x,b.x), vsl_max1(a.y,b.y), vsl_max1(a.z,b.z)}; }\n"
"VSL_FN vsl_v3 vsl_min3(vsl_v3 a, vsl_v3 b) { return (vsl_v3){vsl_min1(a.x,b.x), vsl_min1(a.y,b.y), vsl_min1(a.z,b.z)}; }\n"
"VSL_FN float vsl_fract1(float x) { return x - floorf(x); }\n"
"VSL_FN float vsl_smoothstep(float e0, float e1, float x) { float t = vsl_clamp1((x-e0)/(e1-e0), 0.0f, 1.0f); return t*t*(3.0f-2.0f*t); }\n"
"VSL_FN vsl_v3 vsl_reflect3(vsl_v3 i, vsl_v3 n) { float k = 2.0f * vsl_dot3(n, i); return vsl_sub3(i, vsl_mul3(n, vsl_splat3(k))); }\n"
"#undef VSL_FN\n"
"#endif\n\n";

typedef struct {
    FILE *out;
    const Program *prog;
    const char *prefix;
    FnStage stage;
    bool shared;
    bool in_prepass;
} Gen;

static const VaryingDecl *find_varying(const Program *p, const char *name)
{
    for (int i = 0; i < p->nvaryings_decl; i++)
        if (!strcmp(p->varyings[i].name, name)) return &p->varyings[i];
    return NULL;
}

static const AttrDecl *find_attr(const Program *p, const char *name)
{
    for (int i = 0; i < p->nattrs; i++)
        if (!strcmp(p->attrs[i].name, name)) return &p->attrs[i];
    return NULL;
}

static int find_texture_slot(const Program *p, const char *name)
{
    for (int i = 0; i < p->ntextures; i++)
        if (!strcmp(p->textures[i].name, name)) return p->textures[i].slot;
    return -1;
}

static int find_uniform_slot(const Program *p, const char *name)
{
    for (int i = 0; i < p->nuniforms; i++)
        if (!strcmp(p->uniforms[i].name, name)) return p->uniforms[i].slot;
    return -1;
}

static void emit_expr(Gen *g, const Expr *e);

static void emit_vec_ctor(Gen *g, int width, const Expr *e)
{
    // Flatten scalar/vector constructor arguments into width float components.
    fprintf(g->out, "vsl_mk%d(", width);
    int emitted = 0;
    for (int i = 0; i < e->nargs; i++) {
        const Expr *a = e->args[i];
        int aw = ty_vec_len(a->type);
        if (aw <= 1) {
            if (emitted++) fprintf(g->out, ", ");
            fprintf(g->out, "(float)(");
            emit_expr(g, a);
            fprintf(g->out, ")");
        } else {
            static const char *cs[4] = {"x", "y", "z", "w"};
            for (int c = 0; c < aw && emitted < width; c++) {
                if (emitted++) fprintf(g->out, ", ");
                fprintf(g->out, "(");
                emit_expr(g, a);
                fprintf(g->out, ").%s", cs[c]);
            }
        }
    }
    while (emitted < width) {
        if (emitted++) fprintf(g->out, ", ");
        fprintf(g->out, "0.0f");
    }
    fprintf(g->out, ")");
}

static void emit_as_vec(Gen *g, const Expr *e, int width)
{
    if (ty_is_vec(e->type)) { emit_expr(g, e); return; }
    fprintf(g->out, "vsl_splat%d((float)(", width);
    emit_expr(g, e);
    fprintf(g->out, "))");
}

static void emit_expr(Gen *g, const Expr *e)
{
    switch (e->kind) {
    case EX_INT: fprintf(g->out, "%lld", e->ival); return;
    case EX_FLOAT: {
        char fbuf[64];
        snprintf(fbuf, sizeof(fbuf), "%.9g", e->fval);
        if (!strchr(fbuf, '.') && !strchr(fbuf, 'e') && !strchr(fbuf, 'E'))
            fprintf(g->out, "%s.0f", fbuf);
        else
            fprintf(g->out, "%sf", fbuf);
        return;
    }
    case EX_BOOL: fprintf(g->out, "%d", e->bval ? 1 : 0); return;
    case EX_IDENT: {
        if (find_uniform_slot(g->prog, e->name) >= 0) {
            fprintf(g->out, "(*_u_%s)", e->name);
            return;
        }
        if (g->stage == FN_VERTEX) {
            const AttrDecl *a = find_attr(g->prog, e->name);
            if (a) {
                if (a->type.kind == TY_F32) fprintf(g->out, "_a[%d][0]", a->loc);
                else if (a->type.kind == TY_VEC2) fprintf(g->out, "vsl_mk2(_a[%d][0], _a[%d][1])", a->loc, a->loc);
                else if (a->type.kind == TY_VEC3) fprintf(g->out, "vsl_mk3(_a[%d][0], _a[%d][1], _a[%d][2])", a->loc, a->loc, a->loc);
                else fprintf(g->out, "vsl_mk4(_a[%d][0], _a[%d][1], _a[%d][2], _a[%d][3])", a->loc, a->loc, a->loc, a->loc);
                return;
            }
            if (!strcmp(e->name, "vertex_index")) { fprintf(g->out, "_vi"); return; }
            if (!strcmp(e->name, "instance_index")) { fprintf(g->out, "_ii"); return; }
        }
        if (g->stage == FN_FRAGMENT) {
            if (!strcmp(e->name, "frag_coord")) { fprintf(g->out, "vsl_mk3(_q->x[_l], _q->y[_l], _q->z[_l])"); return; }
            if (!strcmp(e->name, "front_facing")) { fprintf(g->out, "((int)_q->front)"); return; }
        }
        const VaryingDecl *v = find_varying(g->prog, e->name);
        if (v) {
            if (g->stage == FN_VERTEX) {
                fprintf(g->out, "_v_%s", v->name);
            } else {
                if (v->type.kind == TY_F32) fprintf(g->out, "_q->var[%d][_l]", v->offset);
                else if (v->type.kind == TY_VEC2) fprintf(g->out, "vsl_mk2(_q->var[%d][_l], _q->var[%d][_l])", v->offset, v->offset + 1);
                else if (v->type.kind == TY_VEC3) fprintf(g->out, "vsl_mk3(_q->var[%d][_l], _q->var[%d][_l], _q->var[%d][_l])", v->offset, v->offset + 1, v->offset + 2);
                else fprintf(g->out, "vsl_mk4(_q->var[%d][_l], _q->var[%d][_l], _q->var[%d][_l], _q->var[%d][_l])", v->offset, v->offset + 1, v->offset + 2, v->offset + 3);
            }
            return;
        }
        fprintf(g->out, "%s", e->name);
        return;
    }
    case EX_UNARY:
        if (e->op == TK_BANG) { fprintf(g->out, "(!("); emit_expr(g, e->lhs); fprintf(g->out, "))"); return; }
        if (ty_is_vec(e->type)) {
            fprintf(g->out, "vsl_neg%d(", ty_vec_len(e->type));
            emit_expr(g, e->lhs);
            fprintf(g->out, ")");
            return;
        }
        fprintf(g->out, "(-("); emit_expr(g, e->lhs); fprintf(g->out, "))");
        return;
    case EX_BINARY: {
        Type a = e->lhs->type, b = e->rhs->type;
        if (e->op == TK_STAR && a.kind == TY_MAT4 && b.kind == TY_VEC4) {
            fprintf(g->out, "vsl_mul_m4v4("); emit_expr(g, e->lhs); fprintf(g->out, ", "); emit_expr(g, e->rhs); fprintf(g->out, ")");
            return;
        }
        if (e->op == TK_STAR && a.kind == TY_MAT4 && b.kind == TY_MAT4) {
            fprintf(g->out, "vsl_mul_m4m4("); emit_expr(g, e->lhs); fprintf(g->out, ", "); emit_expr(g, e->rhs); fprintf(g->out, ")");
            return;
        }
        if (ty_is_vec(a) || ty_is_vec(b)) {
            int w = ty_is_vec(a) ? ty_vec_len(a) : ty_vec_len(b);
            const char *fn = NULL;
            switch (e->op) {
            case TK_PLUS: fn = "add"; break;
            case TK_MINUS: fn = "sub"; break;
            case TK_STAR: fn = "mul"; break;
            case TK_SLASH: fn = "div"; break;
            default: break;
            }
            if (fn) {
                fprintf(g->out, "vsl_%s%d(", fn, w);
                emit_as_vec(g, e->lhs, w);
                fprintf(g->out, ", ");
                emit_as_vec(g, e->rhs, w);
                fprintf(g->out, ")");
                return;
            }
        }
        const char *op = "+";
        switch (e->op) {
        case TK_PLUS: op = "+"; break;
        case TK_MINUS: op = "-"; break;
        case TK_STAR: op = "*"; break;
        case TK_SLASH: op = "/"; break;
        case TK_LT: op = "<"; break;
        case TK_LE: op = "<="; break;
        case TK_GT: op = ">"; break;
        case TK_GE: op = ">="; break;
        case TK_EQEQ: op = "=="; break;
        case TK_NEQ: op = "!="; break;
        case TK_ANDAND: op = "&&"; break;
        case TK_OROR: op = "||"; break;
        default: break;
        }
        fprintf(g->out, "("); emit_expr(g, e->lhs); fprintf(g->out, " %s ", op); emit_expr(g, e->rhs); fprintf(g->out, ")");
        return;
    }
    case EX_TERNARY:
        fprintf(g->out, "(("); emit_expr(g, e->lhs); fprintf(g->out, ") ? (");
        emit_expr(g, e->rhs); fprintf(g->out, ") : ("); emit_expr(g, e->third); fprintf(g->out, "))");
        return;
    case EX_MEMBER: {
        if (e->lhs->type.kind == TY_UNIFORM) {
            const UniformDecl *u = &g->prog->uniforms[e->lhs->type.uidx];
            fprintf(g->out, "_u_%s->%s", u->name, e->name);
            return;
        }
        int slen = (int)strlen(e->name);
        static const char *cs[4] = {"x", "y", "z", "w"};
        if (slen == 1) {
            fprintf(g->out, "("); emit_expr(g, e->lhs); fprintf(g->out, ").%s", cs[swizzle_idx(e->name[0])]);
            return;
        }
        fprintf(g->out, "__extension__({ %s _t = (", ty_c(e->lhs->type, g->prefix, ""));
        emit_expr(g, e->lhs);
        fprintf(g->out, "); vsl_mk%d(", slen);
        for (int i = 0; i < slen; i++) {
            if (i) fprintf(g->out, ", ");
            fprintf(g->out, "_t.%s", cs[swizzle_idx(e->name[i])]);
        }
        fprintf(g->out, "); })");
        return;
    }
    case EX_CALL: {
        if (!strcmp(e->name, "vec2")) { emit_vec_ctor(g, 2, e); return; }
        if (!strcmp(e->name, "vec3")) { emit_vec_ctor(g, 3, e); return; }
        if (!strcmp(e->name, "vec4")) { emit_vec_ctor(g, 4, e); return; }
        if (!strcmp(e->name, "f32")) { fprintf(g->out, "(float)("); emit_expr(g, e->args[0]); fprintf(g->out, ")"); return; }
        if (!strcmp(e->name, "i32")) { fprintf(g->out, "(int32_t)("); emit_expr(g, e->args[0]); fprintf(g->out, ")"); return; }
        if (!strcmp(e->name, "u32")) { fprintf(g->out, "(uint32_t)("); emit_expr(g, e->args[0]); fprintf(g->out, ")"); return; }
        if (!strcmp(e->name, "sample")) {
            if (e->sample_pre && e->sample_id >= 0) {
                fprintf(g->out, "vsl_mk4(_s_out_%d[_l][0], _s_out_%d[_l][1], _s_out_%d[_l][2], _s_out_%d[_l][3])",
                        e->sample_id, e->sample_id, e->sample_id, e->sample_id);
                return;
            }
            int slot = find_texture_slot(g->prog, e->args[0]->name);
            fprintf(g->out, "__extension__({ vsl_v2 _uv = (");
            emit_expr(g, e->args[1]);
            fprintf(g->out, "); float _su[4] = {_uv.x,_uv.x,_uv.x,_uv.x}, _sv[4] = {_uv.y,_uv.y,_uv.y,_uv.y}, _so[4][4]; "
                    "VSL_SAMPLE_QUAD(_b->tex[%d], _b->smp[%d], _su, _sv, _so); "
                    "vsl_mk4(_so[0][0], _so[0][1], _so[0][2], _so[0][3]); })", slot, slot);
            return;
        }
        int w = e->nargs > 0 ? ty_vec_len(e->args[0]->type) : 1;
        if (!strcmp(e->name, "dot")) { fprintf(g->out, "vsl_dot%d(", w); }
        else if (!strcmp(e->name, "cross")) { fprintf(g->out, "vsl_cross("); }
        else if (!strcmp(e->name, "normalize")) { fprintf(g->out, "vsl_norm%d(", w); }
        else if (!strcmp(e->name, "length")) { fprintf(g->out, "vsl_len%d(", w); }
        else if (!strcmp(e->name, "clamp")) { fprintf(g->out, "vsl_clamp%d(", w); }
        else if (!strcmp(e->name, "mix")) { fprintf(g->out, "vsl_mix%d(", w); }
        else if (!strcmp(e->name, "max")) { fprintf(g->out, "vsl_max%d(", w); }
        else if (!strcmp(e->name, "min")) { fprintf(g->out, "vsl_min%d(", w); }
        else if (!strcmp(e->name, "pow")) { fprintf(g->out, "powf("); }
        else if (!strcmp(e->name, "sqrt")) { fprintf(g->out, "sqrtf("); }
        else if (!strcmp(e->name, "abs")) { fprintf(g->out, "fabsf("); }
        else if (!strcmp(e->name, "sin")) { fprintf(g->out, "sinf("); }
        else if (!strcmp(e->name, "cos")) { fprintf(g->out, "cosf("); }
        else if (!strcmp(e->name, "floor")) { fprintf(g->out, "floorf("); }
        else if (!strcmp(e->name, "fract")) { fprintf(g->out, "vsl_fract1("); }
        else if (!strcmp(e->name, "reflect")) { fprintf(g->out, "vsl_reflect3("); }
        else if (!strcmp(e->name, "smoothstep")) { fprintf(g->out, "vsl_smoothstep("); }
        else { fprintf(g->out, "%s_fn_%s(", g->prefix, e->name); }
        for (int i = 0; i < e->nargs; i++) {
            if (i) fprintf(g->out, ", ");
            emit_expr(g, e->args[i]);
        }
        fprintf(g->out, ")");
        return;
    }
    }
}

static void emit_stmt(Gen *g, const Stmt *st, int ind);

static void emit_indent(Gen *g, int ind)
{
    for (int i = 0; i < ind; i++) fprintf(g->out, "    ");
}

static void emit_assign_inline(Gen *g, const Stmt *st)
{
    if (st->lhs->kind == EX_IDENT && g->stage == FN_VERTEX) {
        const VaryingDecl *v = find_varying(g->prog, st->lhs->name);
        if (v) {
            fprintf(g->out, "_v_%s = ", v->name);
            emit_expr(g, st->rhs);
            return;
        }
    }
    if (st->op == TK_EQ) {
        emit_expr(g, st->lhs);
        fprintf(g->out, " = ");
        emit_expr(g, st->rhs);
    } else if (ty_is_vec(st->lhs->type)) {
        int w = ty_vec_len(st->lhs->type);
        const char *fn = st->op == TK_PLUSEQ ? "add" : st->op == TK_MINUSEQ ? "sub" : st->op == TK_STAREQ ? "mul" : "div";
        emit_expr(g, st->lhs);
        fprintf(g->out, " = vsl_%s%d(", fn, w);
        emit_expr(g, st->lhs);
        fprintf(g->out, ", ");
        emit_as_vec(g, st->rhs, w);
        fprintf(g->out, ")");
    } else {
        const char *op = st->op == TK_PLUSEQ ? "+=" : st->op == TK_MINUSEQ ? "-=" : st->op == TK_STAREQ ? "*=" : "/=";
        emit_expr(g, st->lhs);
        fprintf(g->out, " %s ", op);
        emit_expr(g, st->rhs);
    }
}

static void emit_stmt(Gen *g, const Stmt *st, int ind)
{
    switch (st->kind) {
    case ST_BLOCK:
        emit_indent(g, ind); fprintf(g->out, "{\n");
        for (int i = 0; i < st->nbody; i++) emit_stmt(g, st->body[i], ind + 1);
        emit_indent(g, ind); fprintf(g->out, "}\n");
        break;
    case ST_LET:
        emit_indent(g, ind);
        fprintf(g->out, "%s %s = ", ty_c(st->type, g->prefix, st->type.kind == TY_UNIFORM ? g->prog->uniforms[st->type.uidx].name : ""), st->name);
        emit_expr(g, st->rhs);
        fprintf(g->out, ";\n");
        break;
    case ST_ASSIGN:
        emit_indent(g, ind);
        emit_assign_inline(g, st);
        fprintf(g->out, ";\n");
        break;
    case ST_IF:
        emit_indent(g, ind);
        fprintf(g->out, "if ("); emit_expr(g, st->cond); fprintf(g->out, ")\n");
        emit_stmt(g, st->then_s, ind);
        if (st->else_s) {
            emit_indent(g, ind); fprintf(g->out, "else\n");
            emit_stmt(g, st->else_s, ind);
        }
        break;
    case ST_WHILE:
        emit_indent(g, ind);
        fprintf(g->out, "while ("); emit_expr(g, st->cond); fprintf(g->out, ")\n");
        emit_stmt(g, st->then_s, ind);
        break;
    case ST_FOR:
        emit_indent(g, ind);
        fprintf(g->out, "for (");
        if (st->init_s) {
            if (st->init_s->kind == ST_LET) {
                fprintf(g->out, "%s %s = ", ty_c(st->init_s->type, g->prefix, ""), st->init_s->name);
                emit_expr(g, st->init_s->rhs);
            } else if (st->init_s->kind == ST_ASSIGN) {
                emit_assign_inline(g, st->init_s);
            }
        }
        fprintf(g->out, "; ");
        if (st->cond) emit_expr(g, st->cond);
        fprintf(g->out, "; ");
        if (st->step_s && st->step_s->kind == ST_ASSIGN) emit_assign_inline(g, st->step_s);
        fprintf(g->out, ")\n");
        emit_stmt(g, st->then_s, ind);
        break;
    case ST_BREAK: emit_indent(g, ind); fprintf(g->out, "break;\n"); break;
    case ST_CONTINUE: emit_indent(g, ind); fprintf(g->out, "continue;\n"); break;
    case ST_DISCARD:
        emit_indent(g, ind);
        fprintf(g->out, "_out->discard |= (1u << _l); continue;\n");
        break;
    case ST_RETURN:
        emit_indent(g, ind);
        if (g->stage == FN_VERTEX) {
            fprintf(g->out, "vsl_v4 _rp = "); emit_expr(g, st->rhs); fprintf(g->out, ";\n");
            emit_indent(g, ind); fprintf(g->out, "_pos[0] = _rp.x; _pos[1] = _rp.y; _pos[2] = _rp.z; _pos[3] = _rp.w;\n");
            for (int i = 0; i < g->prog->nvaryings_decl; i++) {
                const VaryingDecl *v = &g->prog->varyings[i];
                emit_indent(g, ind);
                if (v->type.kind == TY_F32) fprintf(g->out, "_var[%d] = _v_%s;\n", v->offset, v->name);
                else if (v->type.kind == TY_VEC2) fprintf(g->out, "_var[%d] = _v_%s.x; _var[%d] = _v_%s.y;\n", v->offset, v->name, v->offset + 1, v->name);
                else if (v->type.kind == TY_VEC3) fprintf(g->out, "_var[%d] = _v_%s.x; _var[%d] = _v_%s.y; _var[%d] = _v_%s.z;\n", v->offset, v->name, v->offset + 1, v->name, v->offset + 2, v->name);
                else fprintf(g->out, "_var[%d] = _v_%s.x; _var[%d] = _v_%s.y; _var[%d] = _v_%s.z; _var[%d] = _v_%s.w;\n", v->offset, v->name, v->offset + 1, v->name, v->offset + 2, v->name, v->offset + 3, v->name);
            }
            emit_indent(g, ind); fprintf(g->out, "return;\n");
        } else if (g->stage == FN_FRAGMENT) {
            fprintf(g->out, "vsl_v4 _rc = "); emit_expr(g, st->rhs); fprintf(g->out, ";\n");
            emit_indent(g, ind);
            fprintf(g->out, "_out->color[0][_l] = _rc.x; _out->color[1][_l] = _rc.y; _out->color[2][_l] = _rc.z; _out->color[3][_l] = _rc.w;\n");
            emit_indent(g, ind); fprintf(g->out, "continue;\n");
        } else {
            fprintf(g->out, "return");
            if (st->rhs) { fprintf(g->out, " "); emit_expr(g, st->rhs); }
            fprintf(g->out, ";\n");
        }
        break;
    case ST_EXPR:
        emit_indent(g, ind); emit_expr(g, st->lhs); fprintf(g->out, ";\n");
        break;
    }
}

#include "tgsi_emit.inc"

static void emit_program(FILE *out, const Program *prog, const char *prefix, bool shared)
{
    fprintf(out, "// Generated by vslc - do not edit.\n");
    fprintf(out, "#include \"vitra.h\"\n\n");
    fprintf(out, "%s", VSL_RUNTIME_HDR);
    if (shared) {
        fprintf(out, "typedef void (*vsl_sample_quad_fn)(const vitra_texture *, const vitra_sampler *, const float [4], const float [4], float [4][4]);\n");
        fprintf(out, "static vsl_sample_quad_fn _vsl_sample_quad = 0;\n");
        fprintf(out, "void vitra_vsl_bind_rt(vsl_sample_quad_fn fn) { _vsl_sample_quad = fn; }\n");
        fprintf(out, "#define VSL_SAMPLE_QUAD _vsl_sample_quad\n\n");
    } else {
        fprintf(out, "#ifndef VSL_SAMPLE_QUAD\n#define VSL_SAMPLE_QUAD vitra_sample_quad\n#endif\n\n");
    }

    for (int i = 0; i < prog->nuniforms; i++) {
        const UniformDecl *u = &prog->uniforms[i];
        fprintf(out, "typedef struct {\n");
        for (int f = 0; f < u->nfields; f++) {
            fprintf(out, "    %s %s;\n", ty_c(u->fields[f].type, prefix, ""), u->fields[f].name);
        }
        fprintf(out, "} %s_u_%s;\n\n", prefix, u->name);
    }

    Gen g = {out, prog, prefix, FN_HELPER, shared, false};
    for (int i = 0; i < prog->nfuncs; i++) {
        const FuncDecl *fn = &prog->funcs[i];
        if (fn->stage != FN_HELPER) continue;
        fprintf(out, "static inline %s %s_fn_%s(", ty_c(fn->ret, prefix, ""), prefix, fn->name);
        for (int p = 0; p < fn->nparams; p++) {
            if (p) fprintf(out, ", ");
            fprintf(out, "%s %s", ty_c(fn->params[p].type, prefix, ""), fn->params[p].name);
        }
        fprintf(out, ")\n");
        emit_stmt(&g, fn->body, 0);
        fprintf(out, "\n");
    }

    // Vertex shader
    const FuncDecl *vs = &prog->funcs[prog->vs_idx];
    fprintf(out, "static void %s_vs(void *_user, const vitra_bindings *_b, const float *const *_a, "
            "uint32_t _vi, uint32_t _ii, float *_pos, float *_var)\n{\n", prefix);
    fprintf(out, "    (void)_user; (void)_b; (void)_a; (void)_vi; (void)_ii; (void)_pos; (void)_var;\n");
    for (int i = 0; i < prog->nuniforms; i++) {
        const UniformDecl *u = &prog->uniforms[i];
        fprintf(out, "    const %s_u_%s *_u_%s = (const %s_u_%s *)_b->uniforms[%d]; (void)_u_%s;\n",
                prefix, u->name, u->name, prefix, u->name, u->slot, u->name);
    }
    for (int i = 0; i < prog->nvaryings_decl; i++) {
        const VaryingDecl *v = &prog->varyings[i];
        fprintf(out, "    %s _v_%s = {0};\n", ty_c(v->type, prefix, ""), v->name);
    }
    g.stage = FN_VERTEX;
    emit_stmt(&g, vs->body, 1);
    fprintf(out, "}\n\n");

    // Fragment shader
    const FuncDecl *fs = &prog->funcs[prog->fs_idx];
    fprintf(out, "static void %s_fs(void *_user, const vitra_bindings *_b, const vitra_fs_quad *_q, vitra_fs_out *_out)\n{\n", prefix);
    fprintf(out, "    (void)_user; (void)_b; (void)_q; (void)_out;\n");
    for (int i = 0; i < prog->nuniforms; i++) {
        const UniformDecl *u = &prog->uniforms[i];
        fprintf(out, "    const %s_u_%s *_u_%s = (const %s_u_%s *)_b->uniforms[%d]; (void)_u_%s;\n",
                prefix, u->name, u->name, prefix, u->name, u->slot, u->name);
    }
    g.stage = FN_FRAGMENT;
    g.in_prepass = true;
    for (int i = 0; i < prog->nsamples; i++) {
        const Expr *se = prog->samples[i];
        int slot = find_texture_slot(prog, se->args[0]->name);
        fprintf(out, "    float _s_u_%d[4], _s_v_%d[4], _s_out_%d[4][4];\n", se->sample_id, se->sample_id, se->sample_id);
        fprintf(out, "    for (int _l = 0; _l < 4; _l++) {\n");
        fprintf(out, "        vsl_v2 _uv = "); emit_expr(&g, se->args[1]); fprintf(out, ";\n");
        fprintf(out, "        _s_u_%d[_l] = _uv.x; _s_v_%d[_l] = _uv.y;\n", se->sample_id, se->sample_id);
        fprintf(out, "    }\n");
        fprintf(out, "    VSL_SAMPLE_QUAD(_b->tex[%d], _b->smp[%d], _s_u_%d, _s_v_%d, _s_out_%d);\n",
                slot, slot, se->sample_id, se->sample_id, se->sample_id);
    }
    g.in_prepass = false;
    fprintf(out, "    for (int _l = 0; _l < 4; _l++)\n");
    emit_stmt(&g, fs->body, 1);
    fprintf(out, "}\n\n");

    uint32_t flags = prog->uses_discard ? 2u /* VITRA_PIPELINE_DISCARDS */ : 0u;
    char *vs_tgsi = build_tgsi_stage(prog, FN_VERTEX);
    char *fs_tgsi = build_tgsi_stage(prog, FN_FRAGMENT);
    if (!vs_tgsi || !fs_tgsi) {
        free(vs_tgsi); free(fs_tgsi);
        vs_tgsi = NULL; fs_tgsi = NULL;
    }
    char vs_name[160], fs_name[160];
    snprintf(vs_name, sizeof(vs_name), "%s_vs_tgsi", prefix);
    snprintf(fs_name, sizeof(fs_name), "%s_fs_tgsi", prefix);
    emit_c_string_literal(out, vs_name, vs_tgsi);
    emit_c_string_literal(out, fs_name, fs_tgsi);
    free(vs_tgsi);
    free(fs_tgsi);

    if (shared) {
        fprintf(out, "\nvitra_vertex_fn vitra_vsl_vs = %s_vs;\n", prefix);
        fprintf(out, "vitra_fragment_fn vitra_vsl_fs = %s_fs;\n", prefix);
        fprintf(out, "uint32_t vitra_vsl_nvaryings = %du;\n", (unsigned)prog->total_varying_floats);
        fprintf(out, "uint32_t vitra_vsl_flags = %du;\n", (unsigned)flags);
        fprintf(out, "const char *vitra_vsl_vs_tgsi = %s;\n", vs_name);
        fprintf(out, "const char *vitra_vsl_fs_tgsi = %s;\n", fs_name);
    } else {
        fprintf(out, "static const uint32_t %s_nvaryings = %du;\n", prefix, (unsigned)prog->total_varying_floats);
        fprintf(out, "static const uint32_t %s_flags = %du;\n", prefix, (unsigned)flags);
        if (vs_tgsi && fs_tgsi) {
            fprintf(out, "__attribute__((constructor)) static void %s_register_ir(void) {\n", prefix);
            fprintf(out, "    vitra_register_shader_ir(%s_vs, %s_fs, %s, %s);\n",
                    prefix, prefix, vs_name, fs_name);
            fprintf(out, "}\n");
        }
    }
}

static char *read_file_all(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot open '%s': %s", path, strerror(errno));
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) die("cannot stat '%s'", path);
    fseek(f, 0, SEEK_SET);
    char *buf = xcalloc((size_t)sz + 1, 1);
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) die("short read on '%s'", path);
    fclose(f);
    return buf;
}

int main(int argc, char **argv)
{
    const char *in_path = NULL, *out_path = NULL, *prefix = "vsl";
    bool shared = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out_path = argv[++i];
        else if (!strcmp(argv[i], "--prefix") && i + 1 < argc) prefix = argv[++i];
        else if (!strcmp(argv[i], "--shared")) shared = true;
        else if (argv[i][0] != '-') in_path = argv[i];
        else die("unknown argument '%s'", argv[i]);
    }
    if (!in_path || !out_path) die("usage: vslc <input.vsl> -o <output.c> [--prefix <name>] [--shared]");

    char *src = read_file_all(in_path);
    Lexer lx;
    lex_all(&lx, src, in_path);
    Program prog;
    parse_program(&lx, &prog);
    check_program(&prog, in_path);

    FILE *out = fopen(out_path, "wb");
    if (!out) die("cannot write '%s': %s", out_path, strerror(errno));
    emit_program(out, &prog, prefix, shared);
    fclose(out);
    free(lx.data);
    free(src);
    return 0;
}
