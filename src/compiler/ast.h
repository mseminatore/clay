#ifndef CLAY_AST_H
#define CLAY_AST_H

typedef enum {
    NODE_PROGRAM,       /* top-level list of statements */
    NODE_INT_LIT,       /* integer literal: 42 */
    NODE_FLOAT_LIT,     /* float literal: 3.14 */
    NODE_STRING_LIT,    /* string literal: "hello" */
    NODE_IDENT,         /* identifier: foo */
    NODE_SELF,          /* self keyword */
    NODE_ASSIGN,        /* name = expr */
    NODE_SEND,          /* receiver message(args) */
    NODE_BINARY,        /* a + b  (sugar for send) */
    NODE_BLOCK,         /* { |params| body } */
    NODE_METHOD_DEF,    /* name(params) { body } inside clone */
    NODE_SLOT_DEF,      /* name = expr inside clone */
    NODE_CLONE,         /* expr clone({ slots/methods }) */
    NODE_ARRAY_LIT,     /* [a, b, c] */
    NODE_IMPORT,        /* import("path") */
    NODE_TRY_CATCH,     /* try({ ... }) catch({ |e| ... }) */
    NODE_RAISE,         /* raise(expr) */
    NODE_SLOT_ASSIGN,   /* receiver slot = expr */
    NODE_RETURN,        /* return expr */
    NODE_BREAK,         /* break */
    NODE_CONTINUE,      /* continue */
    NODE_DICT_LIT,      /* #{key: val, ...} */
    NODE_DESTRUCTURE    /* [a, b, c] = expr */
} NodeType;

typedef struct AstNode AstNode;

/* Dynamic array of AstNode pointers */
typedef struct {
    AstNode **items;
    int count;
    int capacity;
} NodeList;

struct AstNode {
    NodeType type;
    int line;
    const char *file;   /* source file it was parsed from (imports splice
                           other files' statements into the program) */

    union {
        /* NODE_INT_LIT */
        struct { long long value; } int_lit;

        /* NODE_FLOAT_LIT */
        struct { float value; } float_lit;

        /* NODE_STRING_LIT */
        struct { char *value; int length; } string_lit;   /* length: bytes; value may hold a NUL */

        /* NODE_IDENT */
        struct { char *name; } ident;

        /* NODE_ASSIGN */
        struct {
            char *name;
            AstNode *value;
        } assign;

        /* NODE_SEND */
        struct {
            AstNode *receiver;
            char *message;
            NodeList args;
            int is_super;   /* 1 if receiver is 'super' */
            int is_call;    /* 1 for `foo(args)`: receiver is Ident(foo), message
                             * "value"; a compiler sends `self foo(args)` instead
                             * when foo would resolve to a slot of self */
        } send;

        /* NODE_BINARY */
        struct {
            AstNode *left;
            char *op;
            AstNode *right;
        } binary;

        /* NODE_BLOCK */
        struct {
            NodeList params;  /* list of NODE_IDENT for param names */
            NodeList body;
        } block;

        /* NODE_METHOD_DEF */
        struct {
            char *name;
            NodeList params;
            NodeList body;
        } method_def;

        /* NODE_SLOT_DEF */
        struct {
            char *name;
            AstNode *value;
        } slot_def;

        /* NODE_CLONE */
        struct {
            AstNode *proto;
            NodeList members; /* NODE_SLOT_DEF and NODE_METHOD_DEF */
        } clone;

        /* NODE_ARRAY_LIT */
        struct { NodeList elements; } array_lit;

        /* NODE_IMPORT */
        struct { char *path; char *alias; } import;

        /* NODE_TRY_CATCH */
        struct {
            AstNode *try_block;
            AstNode *catch_block;   /* block with 1 param (error) */
            AstNode *finally_block; /* optional finally block */
        } try_catch;

        /* NODE_RAISE */
        struct { AstNode *expr; } raise;

        /* NODE_SLOT_ASSIGN: receiver slot = value */
        struct {
            AstNode *receiver;
            char *slot_name;
            AstNode *value;
        } slot_assign;

        /* NODE_RETURN: return expr (expr is optional, NULL means return nil) */
        struct { AstNode *expr; } return_stmt;

        /* NODE_DICT_LIT: #{key: val, ...} */
        struct {
            NodeList keys;    /* list of NODE_STRING_LIT for key names */
            NodeList values;  /* list of expressions for values */
        } dict_lit;

        /* NODE_DESTRUCTURE: [a, b, c] = expr */
        struct {
            NodeList targets;   /* list of NODE_IDENT target names */
            AstNode *value;     /* RHS expression */
        } destructure;

        /* NODE_PROGRAM */
        struct { NodeList stmts; } program;
    } as;
};

/* --- API --- */
/* The file new nodes are stamped with; the parser sets it per file */
extern const char *ast_current_file;
AstNode *ast_new(NodeType type, int line);
AstNode *ast_clone(AstNode *node);
void     ast_free(AstNode *node);

void nodelist_init(NodeList *list);
void nodelist_push(NodeList *list, AstNode *node);
void nodelist_free(NodeList *list);

void ast_print(AstNode *node, int indent);

/* Non-local return: does a method body contain `return` inside a block
 * (so the method must catch ReturnSignal)? Does a block's subtree contain any
 * `return` (so it must capture its method's return id)? */
int ast_has_block_return(NodeList *method_body);
/* The same when inlined ifTrue/ifFalse and whileTrue/whileFalse blocks
 * (ast_is_inline_if, ast_is_inline_while) aren't blocks */
int ast_has_block_return_inlined(NodeList *method_body);
/* `c ifTrue { ... }` / `c ifFalse { ... }` with a parameterless block literal */
int ast_is_inline_if(AstNode *n);
int ast_is_inline_if_pair(AstNode *n);
/* `{ c } whileTrue { ... }` / whileFalse with parameterless block literals,
 * whose breaks and continues can all be jumps (see ast.c) */
int ast_is_inline_while(AstNode *n);

/* `n times { |i| ... }` (AST_COUNT_TIMES) or `(a..b) each { |i| ... }`
 * (AST_COUNT_RANGE) that runs in place, else 0; its parameter's name, or
 * NULL for a block without one */
#define AST_COUNT_TIMES 1
#define AST_COUNT_RANGE 2
int ast_inline_count_kind(AstNode *n);
const char *ast_count_param(AstNode *n);
/* Do the statements assign the variable name anywhere, in blocks made there
 * too (not in a method body, which has its own)? */
int ast_assigns_name(NodeList *l, const char *name);

/* break and continue in a block literal passed to a message (not ifTrue,
 * ifFalse or the body of a whileTrue/whileFalse: ast_block_is_loop_arg)
 * belong to it. A break ends the message's call with nil: such a send
 * (ast_send_catches_break) tags its blocks with an id and catches the break
 * carrying it. A continue ends that run of the block with nil. Either one
 * raised in a block run inside it (a try block, `{ ... } value`) is caught
 * by the block: ast_block_sub_raises(block, NODE_BREAK or NODE_CONTINUE). */
int ast_block_is_loop_arg(AstNode *send, AstNode *arg);
int ast_send_catches_break(AstNode *n);
int ast_block_sub_raises(AstNode *block, int kind);
int ast_block_contains_return(AstNode *block);

#endif /* CLAY_AST_H */
