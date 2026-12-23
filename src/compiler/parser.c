/*
 * parser.c - Recursive descent parser for Clay
 *
 * Grammar (simplified):
 *   program     = { statement NEWLINE }
 *   statement   = assignment | expression
 *   assignment  = IDENT "=" expression
 *   expression  = binary
 *   binary      = unary { BINOP unary }
 *   unary       = ( "-" | "!" | "~" ) unary | postfix   (sends negated / not / bitNot;
 *                 a "-" right before a number literal is part of the number)
 *   postfix     = primary { message_send }
 *   message_send = IDENT [ "(" arglist ")" ]
 *   primary     = INT | STRING | IDENT | SELF | "(" expression ")"
 *                | block | "[" arglist "]"
 *   block       = "{" [ "|" params "|" ] { statement NEWLINE } "}"
 *   clone_body  = "{" { slot_or_method NEWLINE } "}"
 */
#include "parser.h"
#include "native_bricks.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _MSC_VER
#define strdup _strdup
#endif

#include "bricks.h"

/* --- File reading helper --- */

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    rewind(f);
    char *buf = len < 0 ? NULL : (char *)malloc((size_t)len + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)len, f);
    buf[got] = '\0';
    fclose(f);
    return buf;
}

/* Resolve a relative import path based on the importing file's directory */
static char *resolve_import_path(const char *base_file, const char *import_path) {
    /* Absolute paths are used as they are */
    if (import_path[0] == '/' || import_path[0] == '\\' ||
        (import_path[0] && import_path[1] == ':')) {
        return strdup(import_path);
    }

    /* Find directory of base_file */
    const char *last_sep = strrchr(base_file, '/');
    const char *last_bsep = strrchr(base_file, '\\');
    if (last_bsep && (!last_sep || last_bsep > last_sep)) last_sep = last_bsep;

    if (!last_sep) {
        /* base_file has no directory component */
        return strdup(import_path);
    }

    size_t dir_len = (size_t)(last_sep - base_file + 1);
    size_t imp_len = strlen(import_path);
    char *result = (char *)malloc(dir_len + imp_len + 1);
    memcpy(result, base_file, dir_len);
    memcpy(result + dir_len, import_path, imp_len);
    result[dir_len + imp_len] = '\0';
    return result;
}

static int already_imported(Parser *p, const char *path) {
    for (ImportEntry *e = p->imported; e; e = e->next) {
        if (strcmp(e->path, path) == 0) return 1;
    }
    return 0;
}

/* An imported file's source text and resolved path: its tokens and AST nodes
 * point into them, so they are kept (reachable) for the life of the process */
typedef struct ImportBuffer {
    char *source;
    char *path;
    struct ImportBuffer *next;
} ImportBuffer;
static ImportBuffer *g_import_buffers = NULL;

static void keep_import_buffers(char *source, char *path) {
    ImportBuffer *b = (ImportBuffer *)malloc(sizeof(ImportBuffer));
    if (!b) return;   /* still usable; only unreachable */
    b->source = source;
    b->path = path;
    b->next = g_import_buffers;
    g_import_buffers = b;
}

static void mark_imported(Parser *p, const char *path) {
    ImportEntry *e = (ImportEntry *)malloc(sizeof(ImportEntry));
    e->path = strdup(path);
    e->next = p->imported;
    p->imported = e;
}

/* --- Utilities --- */

/* Parse errors go to stderr, or to parser_error_hook when a front end (the
 * debug adapter) has no terminal to show them on */
void (*parser_error_hook)(const char *text) = NULL;

static void parser_report(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (parser_error_hook) parser_error_hook(buf);
    else fputs(buf, stderr);
}

static void parser_error(Parser *p, const char *msg) {
    if (p->had_error) return;
    p->had_error = 1;
    parser_report("%s:%d: error: %s (got '%.*s')\n",
            p->filename, p->current.line, msg,
            p->current.length, p->current.start);
}

/* Report an error about the token just consumed (p->previous) */
static void parser_error_prev(Parser *p, const char *msg) {
    if (p->had_error) return;
    p->had_error = 1;
    parser_report("%s:%d: error: %s: %.*s\n",
            p->filename, p->previous.line, msg,
            p->previous.length, p->previous.start);
}

static void parser_advance(Parser *p) {
    p->previous = p->current;
    for (;;) {
        p->current = lexer_next(&p->lexer);
        if (p->current.type != TOK_ERROR) break;
        parser_error(p, p->current.start);
    }
}

static int check(Parser *p, TokenType type) {
    return p->current.type == type;
}

static int match(Parser *p, TokenType type) {
    if (!check(p, type)) return 0;
    parser_advance(p);
    return 1;
}

static void expect(Parser *p, TokenType type, const char *msg) {
    if (check(p, type)) {
        parser_advance(p);
        return;
    }
    parser_error(p, msg);
}

static void skip_newlines(Parser *p) {
    while (check(p, TOK_NEWLINE) || check(p, TOK_SEMICOLON)) {
        parser_advance(p);
    }
}

/* After a statement in a block or method body: a newline, ';' or the closing
 * '}' must follow. Without this, `twice("ha") println` parsed as two
 * statements (`twice` and `("ha") println`) instead of reporting an error. */
static void end_body_statement(Parser *p) {
    if (check(p, TOK_RBRACE) || check(p, TOK_EOF) || p->had_error) return;
    if (!check(p, TOK_NEWLINE) && !check(p, TOK_SEMICOLON)) {
        parser_error(p, "Expected newline or ';' after statement");
        return;
    }
    skip_newlines(p);
}

/* Is the current token a newline, followed (after any more newlines) by a
 * `{` alone on its line? That's an Allman-style clone body:
 *     Point = Object clone
 *     {
 * A `{` with more on its line starts a new statement instead, so
 * `p = Point clone` then `{ i < 3 } whileTrue { ... }` stays two statements.
 * Looks ahead on a copy of the lexer; nothing is consumed. */
static int newlines_then_lbrace(Parser *p) {
    if (!check(p, TOK_NEWLINE)) return 0;
    Lexer look = p->lexer;
    Token t;
    do { t = lexer_next(&look); } while (t.type == TOK_NEWLINE);
    if (t.type != TOK_LBRACE) return 0;
    t = lexer_next(&look);
    return t.type == TOK_NEWLINE || t.type == TOK_EOF;
}

/* Return the operator string if the current token is an overloadable operator,
 * or NULL if not. Does NOT consume the token. */
static const char *operator_method_name(Parser *p) {
    switch (p->current.type) {
        case TOK_PLUS:       return "+";
        case TOK_MINUS:      return "-";
        case TOK_STAR:       return "*";
        case TOK_SLASH:      return "/";
        case TOK_PERCENT:    return "%";
        case TOK_EQUAL:      return "==";
        case TOK_NOT_EQUAL:  return "!=";
        case TOK_LESS:       return "<";
        case TOK_GREATER:    return ">";
        case TOK_LESS_EQ:    return "<=";
        case TOK_GREATER_EQ: return ">=";
        case TOK_AMP:        return "&";
        case TOK_PIPE:       return "|";
        case TOK_CARET:      return "^";
        case TOK_SHL:        return "<<";
        case TOK_SHR:        return ">>";
        default:             return NULL;
    }
}

static char *token_strdup(Token *tok) {
    char *s = (char *)malloc((size_t)tok->length + 1);
    memcpy(s, tok->start, (size_t)tok->length);
    s[tok->length] = '\0';
    return s;
}

/* Process C-style escape sequences in a string literal. The result may hold
 * NUL bytes (\0, \x00): *out_len is its length. */
static char *process_escapes(const char *raw, int len, int *out_len) {
    char *out = (char *)malloc((size_t)len + 1);
    int j = 0;
    for (int i = 0; i < len; i++) {
        if (raw[i] == '\\' && i + 1 < len) {
            switch (raw[i + 1]) {
                case 'n':  out[j++] = '\n'; i++; break;
                case 't':  out[j++] = '\t'; i++; break;
                case 'r':  out[j++] = '\r'; i++; break;
                case '\\': out[j++] = '\\'; i++; break;
                case '"':  out[j++] = '"';  i++; break;
                case '0':  out[j++] = '\0'; i++; break;
                case '$':
                    /* \${ is a literal ${ (any other \$ keeps its backslash) */
                    if (i + 2 < len && raw[i + 2] == '{') { out[j++] = '$'; i++; break; }
                    out[j++] = raw[i];
                    break;
                case 'x': {
                    /* \xHH — hex escape */
                    if (i + 3 < len) {
                        char hex[3] = { raw[i+2], raw[i+3], '\0' };
                        char *end;
                        long val = strtol(hex, &end, 16);
                        if (end == hex + 2) {
                            out[j++] = (char)val;
                            i += 3;
                            break;
                        }
                    }
                    out[j++] = raw[i];
                    break;
                }
                default:   out[j++] = raw[i]; break;
            }
        } else {
            out[j++] = raw[i];
        }
    }
    out[j] = '\0';
    if (out_len) *out_len = j;
    return out;
}

/* Value of a character literal body (the raw text between the quotes): one
 * escape (n t r 0 backslash, single or double quote, or xHH) or one UTF-8
 * encoded character, whose code point is the value. Returns NULL and sets
 * *out, or an error message. */
static const char *decode_char_literal(const char *s, int len, long long *out) {
    if (len == 0) return "empty character literal";
    if (s[0] == '\\') {
        if (len == 2) {
            switch (s[1]) {
                case 'n':  *out = '\n'; return NULL;
                case 't':  *out = '\t'; return NULL;
                case 'r':  *out = '\r'; return NULL;
                case '0':  *out = 0;    return NULL;
                case '\\': *out = '\\'; return NULL;
                case '\'': *out = '\''; return NULL;
                case '"':  *out = '"';  return NULL;
                default:   break;
            }
        } else if (len == 4 && s[1] == 'x' &&
                   isxdigit((unsigned char)s[2]) && isxdigit((unsigned char)s[3])) {
            char hex[3] = { s[2], s[3], '\0' };
            *out = strtol(hex, NULL, 16);
            return NULL;
        }
        return "invalid escape in character literal";
    }
    unsigned char b0 = (unsigned char)s[0];
    int n = b0 < 0x80 ? 1 : (b0 & 0xE0) == 0xC0 ? 2 : (b0 & 0xF0) == 0xE0 ? 3 :
            (b0 & 0xF8) == 0xF0 ? 4 : 0;
    if (n == 0) return "invalid UTF-8 in character literal";
    long long cp = n == 1 ? b0 : n == 2 ? (b0 & 0x1F) : n == 3 ? (b0 & 0x0F) : (b0 & 0x07);
    for (int i = 1; i < n && i < len; i++) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) return "invalid UTF-8 in character literal";
        cp = (cp << 6) | ((unsigned char)s[i] & 0x3F);
    }
    if (len > n) return "character literal must be a single character";
    if (len < n) return "invalid UTF-8 in character literal";
    *out = cp;
    return NULL;
}

/* --- Forward declarations --- */
static AstNode *parse_expression(Parser *p);
static AstNode *parse_statement(Parser *p);
static AstNode *parse_block(Parser *p);

/* Expand NODE_DESTRUCTURE into multiple assignments.
 * [a, b] = expr  →  __destr1 = expr; a = __destr1 at(0); b = __destr1 at(1)
 * Each site in a file has its own hidden name (numbered per file), so one in a
 * block is never the file's top-level variable of the same name (which would
 * make it a global the block shares, e.g. between parallelMap threads). At the
 * top level the name is a global: `top` adds `__destr1 = nil` after, so the
 * source isn't kept alive. Appends the expanded statements to 'list' and frees
 * the original node. selfhost/clay-parser desugarDestructure is the same. */
static void desugar_destructure(Parser *p, AstNode *stmt, NodeList *list, int top) {
    int line = stmt->line;
    char name[32];
    snprintf(name, sizeof(name), "__destr%d", ++p->destr_count);
    /* __destrN = value */
    AstNode *tmp = ast_new(NODE_ASSIGN, line);
    tmp->as.assign.name = strdup(name);
    tmp->as.assign.value = stmt->as.destructure.value;
    stmt->as.destructure.value = NULL;
    nodelist_push(list, tmp);
    /* target_i = __destr_src at(i) */
    for (int i = 0; i < stmt->as.destructure.targets.count; i++) {
        char *tname = stmt->as.destructure.targets.items[i]->as.ident.name;
        AstNode *src = ast_new(NODE_IDENT, line);
        src->as.ident.name = strdup(name);
        AstNode *idx = ast_new(NODE_INT_LIT, line);
        idx->as.int_lit.value = (long)i;
        AstNode *at = ast_new(NODE_SEND, line);
        at->as.send.receiver = src;
        at->as.send.message = strdup("at");
        at->as.send.is_super = 0;
        nodelist_init(&at->as.send.args);
        nodelist_push(&at->as.send.args, idx);
        AstNode *assign = ast_new(NODE_ASSIGN, line);
        assign->as.assign.name = strdup(tname);
        assign->as.assign.value = at;
        nodelist_push(list, assign);
    }
    if (top) {
        AstNode *nil = ast_new(NODE_IDENT, line);
        nil->as.ident.name = strdup("nil");
        AstNode *reset = ast_new(NODE_ASSIGN, line);
        reset->as.assign.name = strdup(name);
        reset->as.assign.value = nil;
        nodelist_push(list, reset);
    }
    ast_free(stmt);
}

/* --- Primary --- */

/* --- String interpolation: finding the end of ${ expression } ---
 * The expression may hold string and character literals, whose quotes and braces
 * do not end the interpolation (lexer.c skips them the same way to find the end of
 * the string token): "v=${d get("k")}", "${ c == '}' }" */
#define INTERP_MAX_DEPTH 32

static int interp_end_at(const char *s, int len, int i, int depth);

/* Index just past a string nested in an interpolation, i being after its opening
 * quote(s); -1 if the text ends first */
static int interp_skip_string(const char *s, int len, int i, int triple, int depth) {
    if (depth > INTERP_MAX_DEPTH) return -1;
    while (i < len) {
        char c = s[i];
        if (triple ? (c == '"' && i + 2 < len && s[i + 1] == '"' && s[i + 2] == '"') : c == '"')
            return i + (triple ? 3 : 1);
        if (c == '\\' && !triple) { i += 2; continue; }
        if (c == '$' && i + 1 < len && s[i + 1] == '{') {
            int end = interp_end_at(s, len, i + 2, depth + 1);
            if (end < 0 || end >= len) return -1;
            i = end + 1;
            continue;
        }
        i++;
    }
    return -1;
}

/* Index of the `}` that closes an interpolation whose text starts at i (just after
 * the `${`); -1 if there is none */
static int interp_end_at(const char *s, int len, int i, int depth) {
    int braces = 1;
    while (i < len) {
        char c = s[i++];
        if (c == '{') {
            braces++;
        } else if (c == '}') {
            if (--braces == 0) return i - 1;
        } else if (c == '"') {
            int triple = i + 1 < len && s[i] == '"' && s[i + 1] == '"';
            if (triple) i += 2;
            i = interp_skip_string(s, len, i, triple, depth);
            if (i < 0) return -1;
        } else if (c == '\'') {
            while (i < len && s[i] != '\'' && s[i] != '\n') {
                if (s[i] == '\\') i++;
                i++;
            }
            if (i < len && s[i] == '\'') i++;
        }
    }
    return -1;
}

static AstNode *parse_primary(Parser *p) {
    if (p->had_error) return NULL;

    /* A negative number literal: parse_unary leaves a minus right before a
     * number to the literal */
    if (match(p, TOK_MINUS)) {
        AstNode *operand = parse_primary(p);
        if (!operand) return NULL;
        if (operand->type == NODE_INT_LIT) operand->as.int_lit.value = -operand->as.int_lit.value;
        else if (operand->type == NODE_FLOAT_LIT) operand->as.float_lit.value = -operand->as.float_lit.value;
        return operand;
    }

    /* Integer literal */
    if (match(p, TOK_INT)) {
        AstNode *node = ast_new(NODE_INT_LIT, p->previous.line);
        char *s = token_strdup(&p->previous);
        errno = 0;
        long long v;
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) v = strtoll(s + 2, NULL, 16);
        else if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) v = strtoll(s + 2, NULL, 2);
        else v = strtoll(s, NULL, 10);
        /* Integers are tagged 62-bit values (INTPTR_MAX >> 2 on 64-bit hosts) */
        if (errno == ERANGE || v > (long long)(INTPTR_MAX >> 2)) {
            free(s);
            parser_error_prev(p, "integer literal is too large for a 62-bit integer (use a float, e.g. 1e19)");
            return node;
        }
        node->as.int_lit.value = v;
        free(s);
        return node;
    }

    /* Float literal */
    if (match(p, TOK_FLOAT)) {
        AstNode *node = ast_new(NODE_FLOAT_LIT, p->previous.line);
        char *s = token_strdup(&p->previous);
        node->as.float_lit.value = (float)strtod(s, NULL);
        free(s);
        return node;
    }

    /* String literal */
    if (match(p, TOK_STRING)) {
        AstNode *node = ast_new(NODE_STRING_LIT, p->previous.line);
        node->as.string_lit.value = process_escapes(p->previous.start, p->previous.length,
                                                    &node->as.string_lit.length);
        return node;
    }

    /* Character literal: 'a' is the integer code point */
    if (match(p, TOK_CHAR)) {
        AstNode *node = ast_new(NODE_INT_LIT, p->previous.line);
        long long cp = 0;
        const char *err = decode_char_literal(p->previous.start, p->previous.length, &cp);
        if (err) {
            parser_error_prev(p, err);
            return node;
        }
        node->as.int_lit.value = cp;
        return node;
    }

    /* Interpolated string: "text ${expr} more text" */
    if (match(p, TOK_INTERP_STRING)) {
        int line = p->previous.line;
        char *raw = token_strdup(&p->previous);
        int len = (int)strlen(raw);
        AstNode *result = NULL;

        int pos = 0;
        while (pos < len) {
            /* Find next ${ */
            int start = pos;
            while (pos < len) {
                if (raw[pos] == '\\' && pos + 1 < len) { pos += 2; continue; }  /* escaped: \${ is text */
                if (pos < len - 1 && raw[pos] == '$' && raw[pos + 1] == '{') break;
                pos++;
            }

            /* Emit literal fragment if any */
            if (pos > start) {
                AstNode *lit = ast_new(NODE_STRING_LIT, line);
                lit->as.string_lit.value = process_escapes(raw + start, pos - start,
                                                           &lit->as.string_lit.length);
                if (!result) {
                    result = lit;
                } else {
                    AstNode *concat = ast_new(NODE_BINARY, line);
                    concat->as.binary.left = result;
                    concat->as.binary.op = strdup("+");
                    concat->as.binary.right = lit;
                    result = concat;
                }
            }

            if (pos >= len) break; /* no more interpolations */

            /* Skip ${ */
            pos += 2;
            /* Find the matching }, stepping over string and character literals in the
               expression. (If they do not add up, count the braces alone, as before.) */
            int expr_start = pos;
            int close = interp_end_at(raw, len, pos, 0);
            if (close >= 0) {
                pos = close;
            } else {
                int depth = 1;
                while (pos < len && depth > 0) {
                    if (raw[pos] == '{') depth++;
                    else if (raw[pos] == '}') depth--;
                    if (depth > 0) pos++;
                }
            }

            /* Extract expression text and parse it */
            int expr_len = pos - expr_start;
            char *expr_text = (char *)malloc((size_t)(expr_len + 1));
            memcpy(expr_text, raw + expr_start, (size_t)expr_len);
            expr_text[expr_len] = '\0';

            /* Parse the expression */
            Parser sub;
            lexer_init(&sub.lexer, expr_text);
            sub.lexer.line = line;   /* nodes and errors report the string's line */
            sub.had_error = 0;
            sub.filename = p->filename;
            sub.imported = NULL;
            sub.destr_count = 0;
            parser_advance(&sub);
            AstNode *expr = parse_expression(&sub);
            if (sub.had_error) p->had_error = 1;
            free(expr_text);

            if (expr) {
                /* Wrap in toString send */
                AstNode *toStr = ast_new(NODE_SEND, line);
                toStr->as.send.receiver = expr;
                toStr->as.send.message = strdup("toString");
                nodelist_init(&toStr->as.send.args);

                if (!result) {
                    /* Start with empty string so result is always a string */
                    AstNode *empty = ast_new(NODE_STRING_LIT, line);
                    empty->as.string_lit.value = strdup("");
                    AstNode *concat = ast_new(NODE_BINARY, line);
                    concat->as.binary.left = empty;
                    concat->as.binary.op = strdup("+");
                    concat->as.binary.right = toStr;
                    result = concat;
                } else {
                    AstNode *concat = ast_new(NODE_BINARY, line);
                    concat->as.binary.left = result;
                    concat->as.binary.op = strdup("+");
                    concat->as.binary.right = toStr;
                    result = concat;
                }
            }

            if (pos < len) pos++; /* skip closing } */
        }

        free(raw);
        if (!result) {
            result = ast_new(NODE_STRING_LIT, line);
            result->as.string_lit.value = strdup("");
        }
        return result;
    }

    /* try/catch expression */
    if (match(p, TOK_TRY)) {
        int line = p->previous.line;
        AstNode *try_block;
        if (check(p, TOK_LBRACE)) {
            try_block = parse_block(p);
        } else {
            expect(p, TOK_LPAREN, "Expected '{' or '(' after try");
            try_block = parse_block(p);
            expect(p, TOK_RPAREN, "Expected ')' after try block");
        }
        skip_newlines(p);
        AstNode *catch_block = NULL;
        if (match(p, TOK_CATCH)) {
            if (check(p, TOK_LBRACE)) {
                catch_block = parse_block(p);
            } else {
                expect(p, TOK_LPAREN, "Expected '{' or '(' after catch");
                catch_block = parse_block(p);
                expect(p, TOK_RPAREN, "Expected ')' after catch block");
            }
        }
        /* Peek for finally — save full parser state, skip newlines, check for TOK_FINALLY */
        AstNode *finally_block = NULL;
        {
            Token saved_current = p->current;
            Token saved_previous = p->previous;
            Lexer saved_lexer = p->lexer;
            skip_newlines(p);
            if (match(p, TOK_FINALLY)) {
                if (check(p, TOK_LBRACE)) {
                    finally_block = parse_block(p);
                } else {
                    expect(p, TOK_LPAREN, "Expected '{' or '(' after finally");
                    finally_block = parse_block(p);
                    expect(p, TOK_RPAREN, "Expected ')' after finally block");
                }
            } else {
                /* No finally — restore full parser state */
                p->current = saved_current;
                p->previous = saved_previous;
                p->lexer = saved_lexer;
            }
        }
        AstNode *node = ast_new(NODE_TRY_CATCH, line);
        node->as.try_catch.try_block = try_block;
        node->as.try_catch.catch_block = catch_block;
        node->as.try_catch.finally_block = finally_block;
        return node;
    }

    /* raise expression */
    if (match(p, TOK_RAISE)) {
        int line = p->previous.line;
        expect(p, TOK_LPAREN, "Expected '(' after raise");
        AstNode *expr = parse_expression(p);
        expect(p, TOK_RPAREN, "Expected ')' after raise argument");
        AstNode *node = ast_new(NODE_RAISE, line);
        node->as.raise.expr = expr;
        return node;
    }

    /* Identifier, or a call `foo(args)`: Send(Ident(foo), "value", args)
     * marked is_call. The compilers send `self foo(args)` instead when foo
     * would resolve to a slot or method of self, so `foo(x)` runs a block held
     * in a variable and calls a method of self without writing `self`. */
    if (match(p, TOK_IDENT)) {
        AstNode *node = ast_new(NODE_IDENT, p->previous.line);
        node->as.ident.name = token_strdup(&p->previous);
        if (match(p, TOK_LPAREN)) {
            AstNode *call = ast_new(NODE_SEND, node->line);
            call->as.send.receiver = node;
            call->as.send.message = strdup("value");
            call->as.send.is_call = 1;
            nodelist_init(&call->as.send.args);
            if (!check(p, TOK_RPAREN)) {
                nodelist_push(&call->as.send.args, parse_expression(p));
                while (match(p, TOK_COMMA)) {
                    skip_newlines(p);
                    nodelist_push(&call->as.send.args, parse_expression(p));
                }
            }
            expect(p, TOK_RPAREN, "Expected ')'");
            /* Trailing block: repeat(3) { ... } */
            if (check(p, TOK_LBRACE)) {
                nodelist_push(&call->as.send.args, parse_block(p));
            }
            return call;
        }
        return node;
    }

    /* Self */
    if (match(p, TOK_SELF)) {
        return ast_new(NODE_SELF, p->previous.line);
    }

    /* Super — returns NODE_SELF; parse_postfix marks the send as is_super */
    if (match(p, TOK_SUPER)) {
        if (!check(p, TOK_IDENT)) {
            parser_error(p, "Expected method name after 'super'");
            return ast_new(NODE_SELF, p->previous.line);
        }
        /* We return NODE_SELF but tag it so parse_postfix can detect it.
         * Reuse the int_lit.value field (NODE_SELF doesn't use the union). */
        AstNode *node = ast_new(NODE_SELF, p->previous.line);
        node->as.int_lit.value = 1; /* marker for super */
        return node;
    }

    /* Parenthesized expression */
    if (match(p, TOK_LPAREN)) {
        AstNode *expr = parse_expression(p);
        expect(p, TOK_RPAREN, "Expected ')'");
        return expr;
    }

    /* Block */
    if (check(p, TOK_LBRACE)) {
        return parse_block(p);
    }

    /* Array literal */
    if (match(p, TOK_LBRACKET)) {
        AstNode *node = ast_new(NODE_ARRAY_LIT, p->previous.line);
        nodelist_init(&node->as.array_lit.elements);
        skip_newlines(p);   /* elements may start on the next line */
        if (!check(p, TOK_RBRACKET)) {
            nodelist_push(&node->as.array_lit.elements, parse_expression(p));
            skip_newlines(p);
            while (match(p, TOK_COMMA)) {
                skip_newlines(p);
                nodelist_push(&node->as.array_lit.elements, parse_expression(p));
                skip_newlines(p);
            }
        }
        expect(p, TOK_RBRACKET, "Expected ']'");
        return node;
    }

    /* Dict literal: #{key: value, ...} */
    if (match(p, TOK_HASH_LBRACE)) {
        int line = p->previous.line;
        AstNode *node = ast_new(NODE_DICT_LIT, line);
        nodelist_init(&node->as.dict_lit.keys);
        nodelist_init(&node->as.dict_lit.values);
        skip_newlines(p);
        if (!check(p, TOK_RBRACE)) {
            /* Parse first key: value pair */
            while (1) {
                skip_newlines(p);
                AstNode *key = NULL;
                if (match(p, TOK_IDENT)) {
                    key = ast_new(NODE_STRING_LIT, p->previous.line);
                    key->as.string_lit.value = token_strdup(&p->previous);
                    key->as.string_lit.length = p->previous.length;
                } else if (match(p, TOK_STRING)) {
                    key = ast_new(NODE_STRING_LIT, p->previous.line);
                    key->as.string_lit.value = process_escapes(p->previous.start, p->previous.length,
                                                               &key->as.string_lit.length);
                    if ((int)strlen(key->as.string_lit.value) != key->as.string_lit.length)
                        parser_error_prev(p, "A Dict key can't contain a NUL byte");
                } else {
                    parser_error(p, "Expected key name or string in dict literal");
                    break;
                }
                expect(p, TOK_COLON, "Expected ':' after dict key");
                AstNode *val = parse_expression(p);
                nodelist_push(&node->as.dict_lit.keys, key);
                nodelist_push(&node->as.dict_lit.values, val);
                skip_newlines(p);
                if (!match(p, TOK_COMMA)) break;
            }
        }
        skip_newlines(p);
        expect(p, TOK_RBRACE, "Expected '}' to close dict literal");
        return node;
    }

    parser_error(p, "Expected expression");
    return NULL;
}

/* --- Block --- */

static AstNode *parse_block(Parser *p) {
    expect(p, TOK_LBRACE, "Expected '{'");
    int line = p->previous.line;
    AstNode *node = ast_new(NODE_BLOCK, line);
    nodelist_init(&node->as.block.params);
    nodelist_init(&node->as.block.body);

    skip_newlines(p);

    /* Empty parameter list: || */
    if (match(p, TOK_OR)) {
        skip_newlines(p);
    }
    /* Check for |param1, param2| */
    else if (check(p, TOK_PIPE)) {
        parser_advance(p);
        if (!check(p, TOK_PIPE)) {
            /* Parse parameter names */
            expect(p, TOK_IDENT, "Expected parameter name");
            AstNode *param = ast_new(NODE_IDENT, p->previous.line);
            param->as.ident.name = token_strdup(&p->previous);
            nodelist_push(&node->as.block.params, param);

            while (match(p, TOK_COMMA)) {
                expect(p, TOK_IDENT, "Expected parameter name");
                param = ast_new(NODE_IDENT, p->previous.line);
                param->as.ident.name = token_strdup(&p->previous);
                nodelist_push(&node->as.block.params, param);
            }
        }
        expect(p, TOK_PIPE, "Expected '|'");
        skip_newlines(p);
    }

    /* Parse body */
    while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF) && !p->had_error) {
        AstNode *stmt = parse_statement(p);
        if (stmt) {
            if (stmt->type == NODE_DESTRUCTURE) {
                desugar_destructure(p, stmt, &node->as.block.body, 0);
            } else {
                nodelist_push(&node->as.block.body, stmt);
            }
        }
        end_body_statement(p);
    }

    expect(p, TOK_RBRACE, "Expected '}'");
    return node;
}

/* --- Clone body: { slot = val \n method(params) { body } } --- */

static AstNode *parse_clone_body(Parser *p) {
    expect(p, TOK_LBRACE, "Expected '{'");
    int line = p->previous.line;
    AstNode *node = ast_new(NODE_CLONE, line);
    node->as.clone.proto = NULL; /* set by caller */
    nodelist_init(&node->as.clone.members);

    skip_newlines(p);

    while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF) && !p->had_error) {
        /* Accept identifiers or operator tokens as member names */
        const char *op_name = operator_method_name(p);
        if (!check(p, TOK_IDENT) && !op_name) {
            parser_error(p, "Expected slot or method name in clone body");
            break;
        }

        parser_advance(p); /* consume the identifier or operator */
        char *name = op_name ? strdup(op_name) : token_strdup(&p->previous);
        int member_line = p->previous.line;

        if (match(p, TOK_ASSIGN)) {
            /* Slot definition: name = expr */
            AstNode *slot = ast_new(NODE_SLOT_DEF, member_line);
            slot->as.slot_def.name = name;
            slot->as.slot_def.value = parse_expression(p);
            nodelist_push(&node->as.clone.members, slot);
        } else if (match(p, TOK_LPAREN)) {
            /* Method definition: name(params) { body } */
            AstNode *method = ast_new(NODE_METHOD_DEF, member_line);
            method->as.method_def.name = name;
            nodelist_init(&method->as.method_def.params);
            nodelist_init(&method->as.method_def.body);

            /* Parse params (with optional defaults: name = expr) */
            if (!check(p, TOK_RPAREN)) {
                /* Parse first param */
                if (check(p, TOK_DOT) && p->current.start[0] == '.' && p->current.start[1] == '.' && p->current.start[2] == '.') {
                    /* ...rest param — handled by existing varargs logic */
                }
                expect(p, TOK_IDENT, "Expected parameter name");
                AstNode *param = ast_new(NODE_IDENT, p->previous.line);
                param->as.ident.name = token_strdup(&p->previous);
                if (match(p, TOK_ASSIGN)) {
                    /* Default value: rewrite as NODE_ASSIGN(name, default_expr) */
                    AstNode *def = ast_new(NODE_ASSIGN, param->line);
                    def->as.assign.name = strdup(param->as.ident.name);
                    def->as.assign.value = parse_expression(p);
                    ast_free(param);
                    param = def;
                }
                nodelist_push(&method->as.method_def.params, param);
                while (match(p, TOK_COMMA)) {
                    expect(p, TOK_IDENT, "Expected parameter name");
                    param = ast_new(NODE_IDENT, p->previous.line);
                    param->as.ident.name = token_strdup(&p->previous);
                    if (match(p, TOK_ASSIGN)) {
                        AstNode *def = ast_new(NODE_ASSIGN, param->line);
                        def->as.assign.name = strdup(param->as.ident.name);
                        def->as.assign.value = parse_expression(p);
                        ast_free(param);
                        param = def;
                    }
                    nodelist_push(&method->as.method_def.params, param);
                }
            }
            expect(p, TOK_RPAREN, "Expected ')'");
            skip_newlines(p);

            /* Parse method body */
            expect(p, TOK_LBRACE, "Expected '{' for method body");
            skip_newlines(p);
            while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF) && !p->had_error) {
                AstNode *stmt = parse_statement(p);
                if (stmt) {
                    if (stmt->type == NODE_DESTRUCTURE) {
                        desugar_destructure(p, stmt, &method->as.method_def.body, 0);
                    } else {
                        nodelist_push(&method->as.method_def.body, stmt);
                    }
                }
                end_body_statement(p);
            }
            expect(p, TOK_RBRACE, "Expected '}'");
            nodelist_push(&node->as.clone.members, method);
        } else {
            parser_error(p, "Expected '=' or '(' after name in clone body");
            free(name);
            break;
        }

        skip_newlines(p);
    }

    expect(p, TOK_RBRACE, "Expected '}'");
    return node;
}

/* --- Postfix (message sends) --- */

static AstNode *parse_postfix(Parser *p) {
    AstNode *expr = parse_primary(p);
    if (!expr) return NULL;

    /* Detect super marker (NODE_SELF with int_lit.value == 1) */
    int next_is_super = (expr->type == NODE_SELF && expr->as.int_lit.value == 1);
    if (next_is_super) expr->as.int_lit.value = 0; /* clear marker */

    for (;;) {
        if (check(p, TOK_IDENT)) {
            /* message send: expr ident or expr ident(args) */
            parser_advance(p);
            char *msg_name = token_strdup(&p->previous);
            int send_line = p->previous.line;

            /* Check for clone with body: expr clone { ... } or expr clone({ ... }).
             * The `{` may be on the next line if it's alone there (Allman). */
            if (strcmp(msg_name, "clone") == 0 && newlines_then_lbrace(p)) {
                while (check(p, TOK_NEWLINE)) parser_advance(p);
            }
            if (strcmp(msg_name, "clone") == 0 && check(p, TOK_LBRACE)) {
                /* Short form: clone { ... } (no parens) */
                AstNode *clone = parse_clone_body(p);
                clone->as.clone.proto = expr;
                clone->line = send_line;
                free(msg_name);
                expr = clone;
                continue;
            }
            if (strcmp(msg_name, "clone") == 0 && check(p, TOK_LPAREN)) {
                parser_advance(p); /* consume ( */
                if (check(p, TOK_LBRACE)) {
                    AstNode *clone = parse_clone_body(p);
                    clone->as.clone.proto = expr;
                    clone->line = send_line;
                    expect(p, TOK_RPAREN, "Expected ')' after clone body");
                    free(msg_name);
                    expr = clone;
                    continue;
                }
                /* Normal clone() with no body */
                AstNode *send = ast_new(NODE_SEND, send_line);
                send->as.send.receiver = expr;
                send->as.send.message = msg_name;
                send->as.send.is_super = next_is_super;
                next_is_super = 0;
                nodelist_init(&send->as.send.args);
                if (!check(p, TOK_RPAREN)) {
                    nodelist_push(&send->as.send.args, parse_expression(p));
                    while (match(p, TOK_COMMA)) {
                        nodelist_push(&send->as.send.args, parse_expression(p));
                    }
                }
                expect(p, TOK_RPAREN, "Expected ')'");
                expr = send;
                continue;
            }

            if (match(p, TOK_LPAREN)) {
                /* Message with args */
                AstNode *send = ast_new(NODE_SEND, send_line);
                send->as.send.receiver = expr;
                send->as.send.message = msg_name;
                send->as.send.is_super = next_is_super;
                next_is_super = 0;
                nodelist_init(&send->as.send.args);
                if (!check(p, TOK_RPAREN)) {
                    nodelist_push(&send->as.send.args, parse_expression(p));
                    while (match(p, TOK_COMMA)) {
                        skip_newlines(p);
                        nodelist_push(&send->as.send.args, parse_expression(p));
                    }
                }
                expect(p, TOK_RPAREN, "Expected ')'");
                /* Trailing block after ident(args...): e.g. reduce(0) { |a,x| a + x } */
                if (check(p, TOK_LBRACE)) {
                    nodelist_push(&send->as.send.args, parse_block(p));
                }
                expr = send;
            } else if (check(p, TOK_LBRACE)) {
                /* Trailing block: ident { ... } → ident with block as single arg */
                AstNode *send = ast_new(NODE_SEND, send_line);
                send->as.send.receiver = expr;
                send->as.send.message = msg_name;
                send->as.send.is_super = next_is_super;
                next_is_super = 0;
                nodelist_init(&send->as.send.args);
                nodelist_push(&send->as.send.args, parse_block(p));
                expr = send;
            } else {
                /* Unary message (no args) */
                AstNode *send = ast_new(NODE_SEND, send_line);
                send->as.send.receiver = expr;
                send->as.send.message = msg_name;
                send->as.send.is_super = next_is_super;
                next_is_super = 0;
                nodelist_init(&send->as.send.args);
                expr = send;
            }
        } else {
            break;
        }
    }

    return expr;
}

/* --- Binary operators --- */

static int is_binary_op(TokenType type) {
    return type == TOK_PLUS || type == TOK_MINUS ||
           type == TOK_STAR || type == TOK_SLASH || type == TOK_PERCENT ||
           type == TOK_EQUAL || type == TOK_NOT_EQUAL ||
           type == TOK_LESS || type == TOK_GREATER ||
           type == TOK_LESS_EQ || type == TOK_GREATER_EQ ||
           type == TOK_AND || type == TOK_OR ||
           type == TOK_NULLCOALESCE ||
           type == TOK_PIPE || type == TOK_CARET || type == TOK_AMP ||
           type == TOK_SHL || type == TOK_SHR ||
           type == TOK_RANGE;
}

static int precedence(TokenType type) {
    switch (type) {
        case TOK_NULLCOALESCE:
            return 1;
        case TOK_RANGE:
            return 2;
        case TOK_OR:
            return 3;
        case TOK_AND:
            return 4;
        case TOK_EQUAL: case TOK_NOT_EQUAL:
            return 5;
        case TOK_LESS: case TOK_GREATER: case TOK_LESS_EQ: case TOK_GREATER_EQ:
            return 6;
        case TOK_PIPE:
            return 7;
        case TOK_CARET:
            return 8;
        case TOK_AMP:
            return 9;
        case TOK_SHL: case TOK_SHR:
            return 10;
        case TOK_PLUS: case TOK_MINUS:
            return 11;
        case TOK_STAR: case TOK_SLASH: case TOK_PERCENT:
            return 12;
        default: return 0;
    }
}

/* The unary operators are sends: -x of negated, !x of not, ~x of bitNot.
 * Like the binary ones they bind looser than messages, so each applies to the
 * whole message expression after it: -p length is -(p length), !s isEmpty is
 * !(s isEmpty). A minus right before a number literal is part of the number:
 * -5 abs is (-5) abs, which is 5. */
static AstNode *parse_unary(Parser *p) {
    const char *msg = NULL;
    if (check(p, TOK_MINUS)) {
        Lexer look = p->lexer;
        Token next = lexer_next(&look);
        if (next.type != TOK_INT && next.type != TOK_FLOAT && next.type != TOK_CHAR)
            msg = "negated";
    } else if (check(p, TOK_BANG)) {
        msg = "not";
    } else if (check(p, TOK_TILDE)) {
        msg = "bitNot";
    }
    if (!msg) return parse_postfix(p);
    parser_advance(p);
    int line = p->previous.line;
    AstNode *operand = parse_unary(p);   /* - -x, -~x, ... */
    if (!operand) return NULL;
    AstNode *node = ast_new(NODE_SEND, line);
    node->as.send.receiver = operand;
    node->as.send.message = strdup(msg);
    nodelist_init(&node->as.send.args);
    return node;
}

static AstNode *parse_binary(Parser *p, int min_prec) {
    AstNode *left = parse_unary(p);
    if (!left) return NULL;

    while (is_binary_op(p->current.type) && precedence(p->current.type) >= min_prec) {
        int op_prec = precedence(p->current.type);
        parser_advance(p);
        char *op = token_strdup(&p->previous);
        int line = p->previous.line;

        skip_newlines(p); /* allow line continuation after operator */
        AstNode *right = parse_binary(p, op_prec + 1);

        AstNode *bin = ast_new(NODE_BINARY, line);
        bin->as.binary.left = left;
        bin->as.binary.op = op;
        bin->as.binary.right = right;
        left = bin;
    }

    return left;
}

static AstNode *parse_expression(Parser *p) {
    return parse_binary(p, 1);
}

/* --- Statement --- */

/* Returns the binary operator string for a compound assignment token, or NULL */
static const char *compound_assign_op(TokenType type) {
    switch (type) {
        case TOK_PLUS_ASSIGN:    return "+";
        case TOK_MINUS_ASSIGN:   return "-";
        case TOK_STAR_ASSIGN:    return "*";
        case TOK_SLASH_ASSIGN:   return "/";
        case TOK_PERCENT_ASSIGN: return "%";
        case TOK_AMP_ASSIGN:     return "&";
        case TOK_PIPE_ASSIGN:    return "|";
        case TOK_CARET_ASSIGN:   return "^";
        case TOK_SHL_ASSIGN:     return "<<";
        case TOK_SHR_ASSIGN:     return ">>";
        default:                 return NULL;
    }
}

static AstNode *parse_statement(Parser *p) {
    if (p->had_error) return NULL;

    /* Check for return [expr] */
    if (match(p, TOK_RETURN)) {
        int line = p->previous.line;
        AstNode *node = ast_new(NODE_RETURN, line);
        /* Optional expression — return nil if at end of statement */
        if (check(p, TOK_NEWLINE) || check(p, TOK_SEMICOLON) ||
            check(p, TOK_RBRACE) || check(p, TOK_EOF)) {
            node->as.return_stmt.expr = NULL;
        } else {
            node->as.return_stmt.expr = parse_expression(p);
        }
        return node;
    }

    /* Check for break */
    if (match(p, TOK_BREAK)) {
        return ast_new(NODE_BREAK, p->previous.line);
    }

    /* Check for continue */
    if (match(p, TOK_CONTINUE)) {
        return ast_new(NODE_CONTINUE, p->previous.line);
    }

    /* Check for import("path") [as Name] */
    if (check(p, TOK_IMPORT)) {
        parser_advance(p);
        expect(p, TOK_LPAREN, "Expected '(' after import");
        expect(p, TOK_STRING, "Expected string path in import()");
        char *import_path = token_strdup(&p->previous);
        expect(p, TOK_RPAREN, "Expected ')' after import path");

        char *alias = NULL;
        if (match(p, TOK_AS)) {
            expect(p, TOK_IDENT, "Expected identifier after 'as'");
            alias = token_strdup(&p->previous);
        }

        AstNode *node = ast_new(NODE_IMPORT, p->previous.line);
        node->as.import.path = import_path;
        node->as.import.alias = alias;
        return node;
    }

    /* Check for assignment: IDENT = expr */
    if (check(p, TOK_IDENT)) {
        /* Peek ahead to see if next is '=' (but not '==') */
        Lexer saved_lexer = p->lexer;
        Token saved_current = p->current;

        parser_advance(p);
        Token name_tok = p->previous;

        if (check(p, TOK_ASSIGN)) {
            parser_advance(p);
            AstNode *node = ast_new(NODE_ASSIGN, name_tok.line);
            node->as.assign.name = token_strdup(&name_tok);
            node->as.assign.value = parse_expression(p);
            return node;
        }

        /* Check for compound assignment: IDENT += expr → IDENT = IDENT + expr */
        const char *cop = compound_assign_op(p->current.type);
        if (cop) {
            parser_advance(p); /* consume += etc. */
            AstNode *lhs = ast_new(NODE_IDENT, name_tok.line);
            lhs->as.ident.name = token_strdup(&name_tok);

            AstNode *rhs = parse_expression(p);
            AstNode *binop = ast_new(NODE_BINARY, name_tok.line);
            binop->as.binary.left = lhs;
            binop->as.binary.op = strdup(cop);
            binop->as.binary.right = rhs;

            AstNode *node = ast_new(NODE_ASSIGN, name_tok.line);
            node->as.assign.name = token_strdup(&name_tok);
            node->as.assign.value = binop;
            return node;
        }

        /* Not an assignment — backtrack and parse as expression */
        p->lexer = saved_lexer;
        p->current = saved_current;
    }

    /* Check for destructuring: [a, b, c] = expr */
    if (check(p, TOK_LBRACKET)) {
        Lexer saved_lexer = p->lexer;
        Token saved_current = p->current;
        int destr_line = p->current.line;

        parser_advance(p); /* consume [ */
        /* Try parsing comma-separated identifiers */
        int is_destructure = 0;
        NodeList targets;
        nodelist_init(&targets);
        if (check(p, TOK_IDENT)) {
            AstNode *t = ast_new(NODE_IDENT, p->current.line);
            t->as.ident.name = token_strdup(&p->current);
            nodelist_push(&targets, t);
            parser_advance(p);
            while (match(p, TOK_COMMA)) {
                if (!check(p, TOK_IDENT)) break;
                AstNode *t2 = ast_new(NODE_IDENT, p->current.line);
                t2->as.ident.name = token_strdup(&p->current);
                nodelist_push(&targets, t2);
                parser_advance(p);
            }
            if (match(p, TOK_RBRACKET) && check(p, TOK_ASSIGN)) {
                is_destructure = 1;
            }
        }
        if (is_destructure) {
            parser_advance(p); /* consume = */
            AstNode *node = ast_new(NODE_DESTRUCTURE, destr_line);
            node->as.destructure.targets = targets;
            node->as.destructure.value = parse_expression(p);
            return node;
        }
        /* Not destructuring — backtrack and free temp nodes */
        for (int i = 0; i < targets.count; i++) ast_free(targets.items[i]);
        free(targets.items);
        p->lexer = saved_lexer;
        p->current = saved_current;
    }

    /* Parse as expression, then check for slot assignment pattern:
     * If result is a zero-arg send (e.g. p x) followed by =, it's slot assignment */
    AstNode *expr = parse_expression(p);
    if (expr && expr->type == NODE_SEND && expr->as.send.args.count == 0 &&
        !expr->as.send.is_call && check(p, TOK_ASSIGN)) {
        parser_advance(p); /* consume = */
        AstNode *node = ast_new(NODE_SLOT_ASSIGN, expr->line);
        node->as.slot_assign.receiver = expr->as.send.receiver;
        node->as.slot_assign.slot_name = expr->as.send.message; /* steal the string */
        node->as.slot_assign.value = parse_expression(p);
        /* Free the send node shell without freeing receiver/message */
        expr->as.send.receiver = NULL;
        expr->as.send.message = NULL;
        free(expr);
        return node;
    }

    /* Check for compound slot assignment: obj slot += expr → obj slot = obj slot + expr */
    if (expr && expr->type == NODE_SEND && expr->as.send.args.count == 0 &&
        !expr->as.send.is_call) {
        const char *cop = compound_assign_op(p->current.type);
        if (cop) {
            parser_advance(p); /* consume += etc. */

            /* Build RHS: obj slot + expr → NODE_BINARY(NODE_SEND(recv, slot), op, expr) */
            AstNode *read_slot = ast_new(NODE_SEND, expr->line);
            read_slot->as.send.receiver = ast_clone(expr->as.send.receiver);
            read_slot->as.send.message = strdup(expr->as.send.message);
            nodelist_init(&read_slot->as.send.args);

            AstNode *rhs = parse_expression(p);
            AstNode *binop = ast_new(NODE_BINARY, expr->line);
            binop->as.binary.left = read_slot;
            binop->as.binary.op = strdup(cop);
            binop->as.binary.right = rhs;

            AstNode *node = ast_new(NODE_SLOT_ASSIGN, expr->line);
            node->as.slot_assign.receiver = expr->as.send.receiver;
            node->as.slot_assign.slot_name = expr->as.send.message;
            node->as.slot_assign.value = binop;
            /* Detach from expr so free doesn't recurse into reused pointers */
            expr->as.send.receiver = NULL;
            expr->as.send.message = NULL;
            free(expr);
            return node;
        }
    }

    return expr;
}

/* --- Public API --- */

void parser_init(Parser *p, const char *source, const char *filename) {
    ast_current_file = filename;
    lexer_init(&p->lexer, source);
    p->had_error = 0;
    p->filename = filename;
    p->imported = NULL;
    p->destr_count = 0;
    parser_advance(p); /* prime the parser */
}

/* Bundled bricks directory (see parser_set_lib_dir) */
static char g_lib_dir[BRICK_MAX_PATH] = "";

void parser_set_lib_dir(const char *dir) {
    snprintf(g_lib_dir, sizeof(g_lib_dir), "%s", dir ? dir : "");
}

const char *parser_lib_dir(void) { return g_lib_dir; }

/* Parse an imported file and return its statements */
/* A deprecated brick's import is reported once per run (an import of a
 * deprecated brick from several files counts once), unless
 * CLAY_NO_DEPRECATION is set to something other than "" or "0" */
typedef struct DeprecatedSeen { char *name; struct DeprecatedSeen *next; } DeprecatedSeen;
static DeprecatedSeen *g_deprecated_seen = NULL;

static void warn_deprecated(const Parser *parent, int line, const char *brick, const char *why) {
    const char *off = getenv("CLAY_NO_DEPRECATION");
    if (off && off[0] && strcmp(off, "0") != 0) return;
    for (DeprecatedSeen *d = g_deprecated_seen; d; d = d->next)
        if (strcmp(d->name, brick) == 0) return;
    DeprecatedSeen *d = (DeprecatedSeen *)malloc(sizeof(DeprecatedSeen));
    if (d) {
        d->name = strdup(brick);
        d->next = g_deprecated_seen;
        g_deprecated_seen = d;
    }
    parser_report("%s:%d: warning: brick '%s' is deprecated: %s\n",
                  parent->filename, line, brick, why);
}

static AstNode *parse_import_file(Parser *parent, const char *import_path, int line) {
    char *resolved = NULL;
    char deprecated[sizeof(((BrickManifest *)0)->deprecated)] = "";

    /* Check if this is a brick import.
     * Bricks: no .clay extension, no backslash, doesn't start with "." (relative path).
     * Simple brick: "clay-match" (no /)
     * Monorepo brick: "stdlib/match" (has /) */
    int is_brick = !strstr(import_path, ".clay") &&
                   !strchr(import_path, '\\') &&
                   import_path[0] != '.';
    if (is_brick) {
        /* Try bricks/<path>/brick.json relative to CWD first, then walk
         * up parent directories to find a project root with bricks/. */
        char try_dirs[9][BRICK_MAX_PATH];
        int ndirs = 0;

        /* CWD-relative: bricks, ../bricks, ../../bricks, ... */
        snprintf(try_dirs[ndirs++], BRICK_MAX_PATH, "bricks");
        snprintf(try_dirs[ndirs++], BRICK_MAX_PATH, "../bricks");
        snprintf(try_dirs[ndirs++], BRICK_MAX_PATH, "../../bricks");

        /* Also try relative to source file's directory */
        if (parent->filename) {
            char dir[BRICK_MAX_PATH];
            strncpy(dir, parent->filename, sizeof(dir) - 1);
            dir[sizeof(dir) - 1] = '\0';
            char *sep = strrchr(dir, '/');
            char *bsep = strrchr(dir, '\\');
            if (bsep && (!sep || bsep > sep)) sep = bsep;
            if (sep) {
                *sep = '\0';
                for (int up = 0; up < 3 && ndirs < 8; up++) {
                    snprintf(try_dirs[ndirs++], BRICK_MAX_PATH, "%.*s/bricks",
                             (int)(BRICK_MAX_PATH - 8), dir);
                    sep = strrchr(dir, '/');
                    bsep = strrchr(dir, '\\');
                    if (bsep && (!sep || bsep > sep)) sep = bsep;
                    if (sep) *sep = '\0';
                    else break;
                }
            }
        }

        /* A brick imported by its own name from inside itself (its tests and
         * examples) is that brick: the folder that holds a bricks/ folder on
         * the way up is the project, and if its brick.json names this brick,
         * the import means it. Installed copies don't get a say. */
        for (int d = 0; d < ndirs && !resolved; d++) {
            char root[BRICK_MAX_PATH];
            size_t len = strlen(try_dirs[d]);
            if (len == 6) snprintf(root, sizeof(root), ".");                         /* "bricks" */
            else snprintf(root, sizeof(root), "%.*s", (int)(len - 7), try_dirs[d]);  /* "<dir>/bricks" */
            char self_manifest[BRICK_MAX_PATH * 2];
            snprintf(self_manifest, sizeof(self_manifest), "%s/brick.json", root);
            static BrickManifest self_bm;
            if (brick_parse(self_manifest, &self_bm) == 0 && strcmp(self_bm.name, import_path) == 0 &&
                self_bm.main_file[0]) {
                char self_main[BRICK_MAX_PATH * 2];
                snprintf(self_main, sizeof(self_main), "%s/%s", root, self_bm.main_file);
                struct stat self_st;
                if (stat(self_main, &self_st) == 0) {
                    resolved = strdup(self_main);
                    if (self_bm.native.plugin[0]) native_bricks_note(root, &self_bm.native);
                }
            }
        }

        /* Last, the bricks bundled with Clay: a project's own bricks/ wins */
        if (g_lib_dir[0])
            snprintf(try_dirs[ndirs++], BRICK_MAX_PATH, "%s", g_lib_dir);

        for (int d = 0; d < ndirs && !resolved; d++) {
            char brick_dir[BRICK_MAX_PATH * 2];
            int dlen = snprintf(brick_dir, sizeof(brick_dir), "%s/%s", try_dirs[d], import_path);
            if (dlen < 0 || (size_t)dlen >= sizeof(brick_dir)) continue;   /* too long to be there */
            char manifest_path[BRICK_MAX_PATH * 2 + 16];
            snprintf(manifest_path, sizeof(manifest_path), "%s/brick.json", brick_dir);
            static BrickManifest bm;      /* large: keep it off the stack */
            int prc = brick_parse(manifest_path, &bm);
            if (prc == -2) {
                /* a brick.json that exists but is invalid (e.g. a rejected
                 * native flag): don't quietly import it without its native part */
                parser_report("%s: invalid %s\n", parent->filename, manifest_path);
                parent->had_error = 1;
                return NULL;
            }
            if (prc == 0 && bm.main_file[0]) {
                char brick_main[BRICK_MAX_PATH * 3 + 2];
                snprintf(brick_main, sizeof(brick_main), "%s/%s", brick_dir, bm.main_file);
                struct stat st;
                if (stat(brick_main, &st) == 0) {
                    resolved = strdup(brick_main);
                    snprintf(deprecated, sizeof(deprecated), "%s", bm.deprecated);
                    /* a native brick: its plugin is built and loaded before
                     * the program is compiled (native_bricks.c) */
                    if (bm.native.plugin[0]) native_bricks_note(brick_dir, &bm.native);
                }
            }
            /* Fallback: bricks/<path>/src/main.clay */
            if (!resolved) {
                char fallback[BRICK_MAX_PATH * 2 + 16];
                snprintf(fallback, sizeof(fallback), "%s/src/main.clay", brick_dir);
                struct stat st;
                if (stat(fallback, &st) == 0) {
                    resolved = strdup(fallback);
                }
            }
        }
    }

    if (!resolved) {
        resolved = resolve_import_path(parent->filename, import_path);
    }

    if (already_imported(parent, resolved)) {
        free(resolved);
        return NULL; /* skip double import */
    }
    mark_imported(parent, resolved);
    if (deprecated[0]) warn_deprecated(parent, line, import_path, deprecated);

    char *source = read_file(resolved);
    if (!source) {
        parser_report("%s: cannot open import '%s'\n", parent->filename, resolved);
        parent->had_error = 1;
        free(resolved);
        return NULL;
    }

    Parser import_parser;
    lexer_init(&import_parser.lexer, source);
    import_parser.had_error = 0;
    import_parser.filename = resolved;
    import_parser.imported = parent->imported; /* share import tracking */
    import_parser.destr_count = 0;
    const char *saved_file = ast_current_file;
    ast_current_file = resolved;            /* its nodes come from this file */
    parser_advance(&import_parser);

    AstNode *program = parser_parse(&import_parser);
    ast_current_file = saved_file;

    if (import_parser.had_error) {
        parent->had_error = 1;
    }
    /* Update parent's import list with any new imports from the child */
    parent->imported = import_parser.imported;

    /* source and resolved are needed while the AST references them */
    keep_import_buffers(source, resolved);
    return program;
}

AstNode *parser_parse(Parser *p) {
    AstNode *program = ast_new(NODE_PROGRAM, 1);
    nodelist_init(&program->as.program.stmts);

    skip_newlines(p);

    while (!check(p, TOK_EOF) && !p->had_error) {
        AstNode *stmt = parse_statement(p);
        if (stmt) {
            if (stmt->type == NODE_IMPORT) {
                /* Resolve import: parse the file and splice its statements */
                AstNode *imported = parse_import_file(p, stmt->as.import.path, stmt->line);
                if (imported && imported->type == NODE_PROGRAM) {
                    if (stmt->as.import.alias) {
                        /* Namespaced import: import("foo") as Ns
                         * 1. Execute all imported statements normally (setting globals)
                         * 2. Create Ns = Object clone {}
                         * 3. Copy each top-level assignment as a slot: Ns x = x */
                        int import_line = stmt->line;
                        char *alias = stmt->as.import.alias;

                        /* Splice all imported statements first (they run normally) */
                        for (int i = 0; i < imported->as.program.stmts.count; i++) {
                            nodelist_push(&program->as.program.stmts,
                                          imported->as.program.stmts.items[i]);
                        }

                        /* Then create: Alias = Object clone {} */
                        AstNode *obj_ident = ast_new(NODE_IDENT, import_line);
                        obj_ident->as.ident.name = strdup("Object");
                        AstNode *clone = ast_new(NODE_CLONE, import_line);
                        clone->as.clone.proto = obj_ident;
                        nodelist_init(&clone->as.clone.members);
                        AstNode *obj_ident2 = ast_new(NODE_IDENT, import_line);
                        obj_ident2->as.ident.name = strdup("Object");
                        AstNode *send = ast_new(NODE_SEND, import_line);
                        send->as.send.receiver = obj_ident2;
                        send->as.send.message = strdup("clone");
                        nodelist_init(&send->as.send.args);
                        nodelist_push(&send->as.send.args, (AstNode *)clone);
                        AstNode *ns_assign = ast_new(NODE_ASSIGN, import_line);
                        ns_assign->as.assign.name = strdup(alias);
                        ns_assign->as.assign.value = send;
                        nodelist_push(&program->as.program.stmts, ns_assign);

                        /* Copy each top-level assign as: Alias x = x */
                        for (int i = 0; i < imported->as.program.stmts.count; i++) {
                            AstNode *s = imported->as.program.stmts.items[i];
                            if (s->type == NODE_ASSIGN) {
                                AstNode *ns_ident = ast_new(NODE_IDENT, s->line);
                                ns_ident->as.ident.name = strdup(alias);
                                AstNode *val_ident = ast_new(NODE_IDENT, s->line);
                                val_ident->as.ident.name = strdup(s->as.assign.name);
                                AstNode *sa = ast_new(NODE_SLOT_ASSIGN, s->line);
                                sa->as.slot_assign.receiver = ns_ident;
                                sa->as.slot_assign.slot_name = strdup(s->as.assign.name);
                                sa->as.slot_assign.value = val_ident;
                                nodelist_push(&program->as.program.stmts, sa);
                            }
                        }

                        free(imported->as.program.stmts.items);   /* the nodes moved */
                        imported->as.program.stmts.items = NULL;
                        imported->as.program.stmts.count = 0;
                        ast_free(imported);
                    } else {
                        /* Normal import: splice statements directly */
                        for (int i = 0; i < imported->as.program.stmts.count; i++) {
                            nodelist_push(&program->as.program.stmts,
                                          imported->as.program.stmts.items[i]);
                        }
                        free(imported->as.program.stmts.items);   /* the nodes moved */
                        imported->as.program.stmts.items = NULL;
                        imported->as.program.stmts.count = 0;
                        ast_free(imported);
                    }
                }
                ast_free(stmt); /* free the import node itself */
            } else if (stmt->type == NODE_DESTRUCTURE) {
                desugar_destructure(p, stmt, &program->as.program.stmts, 1);
            } else {
                nodelist_push(&program->as.program.stmts, stmt);
            }
        }
        /* Expect newline or EOF after statement */
        if (!check(p, TOK_EOF) && !check(p, TOK_RBRACE)) {
            if (!check(p, TOK_NEWLINE) && !check(p, TOK_SEMICOLON)) {
                parser_error(p, "Expected newline or ';' after statement");
                break;
            }
            skip_newlines(p);
        }
    }

    return program;
}

void parser_free_imports(Parser *p) {
    ImportEntry *e = p->imported;
    while (e) {
        ImportEntry *next = e->next;
        free(e->path);
        free(e);
        e = next;
    }
    p->imported = NULL;
}
