/* vyto-html: a flat C API over Lexbor's HTML parser, for html.vt.
 *
 * Every Lexbor type stays behind a void*; every integer is int64_t (never
 * long: 32-bit on Windows). Strings go back through one scratch slot per
 * document: a getter stores (pointer, length) and returns the length, and
 * vh_take copies it into a byte[] the caller sized. No string is NUL-scanned,
 * so a byte the parser let through can never shorten a value.
 *
 * Lifetime rules this file keeps, and html.vt relies on:
 *   - A node is never destroyed singly. vh_remove and vh_unwrap only detach;
 *     the node's memory belongs to its document until vh_free. So a node
 *     pointer the Vyto side still holds is valid for as long as it holds the
 *     document, which every HtmlNode does.
 *   - Attributes ARE freed by vh_remove_attr, so no attribute pointer ever
 *     leaves this file. Attributes are reached by (element, index); the
 *     cursor that makes a sequential read O(1) is reset by every edit.
 *   - A tree deeper than max_depth is refused at parse time. Lexbor's
 *     serialiser recurses once per nested <template>; the cap bounds it.
 *
 * Under --freestanding (VT_NO_LIBC) every wrapper TU compiles to nothing and
 * this file's stub arm returns each entry point's failure value instead.
 */
#include <stdint.h>
#include <stddef.h>

#define VH_OK          0
#define VH_ERR_MEMORY  1   /* Lexbor could not allocate, or failed the parse */
#define VH_ERR_DEPTH   2   /* the tree is deeper than max_depth */
#define VH_ERR_CONTEXT 3   /* the fragment context is not a known element */
#define VH_ERR_UNAVAILABLE 4

/* Stable namespace numbers, restated in html.vt. Lexbor's own ids are mapped,
   never passed through, so a renumbering upstream cannot leak. */
#define VH_NS_NONE   0
#define VH_NS_HTML   1
#define VH_NS_SVG    2
#define VH_NS_MATHML 3
#define VH_NS_XLINK  4
#define VH_NS_XML    5
#define VH_NS_XMLNS  6
#define VH_NS_OTHER  7

#ifndef VT_NO_LIBC

#define LEXBOR_STATIC
#include <stdlib.h>
#include <string.h>
#include "lexbor/html/html.h"
#include "lexbor/html/serialize.h"
#include "lexbor/dom/interfaces/character_data.h"
#include "lexbor/dom/interfaces/document_type.h"
#include "lexbor/tag/res.h"
#include "lexbor/core/shs.h"

typedef struct VhDoc {
    lxb_html_document_t *doc;
    lxb_dom_node_t      *root;      /* document node, or the fragment's <html> */
    int64_t              status;
    int64_t              depth;

    const char          *out;       /* the scratch slot vh_take copies from */
    int64_t              out_len;
    char                *buf;       /* owned bytes for serialised output */
    size_t               buf_len, buf_cap;

    lxb_dom_node_t      *cur_el;    /* attribute cursor */
    int64_t              cur_i;
    lxb_dom_attr_t      *cur_a;
} VhDoc;

static int64_t map_ns(uintptr_t ns) {
    switch (ns) {
        case LXB_NS_HTML:  return VH_NS_HTML;
        case LXB_NS_SVG:   return VH_NS_SVG;
        case LXB_NS_MATH:  return VH_NS_MATHML;
        case LXB_NS_XLINK: return VH_NS_XLINK;
        case LXB_NS_XML:   return VH_NS_XML;
        case LXB_NS_XMLNS: return VH_NS_XMLNS;
        case LXB_NS__UNDEF: return VH_NS_NONE;
        default:           return VH_NS_OTHER;
    }
}

static uintptr_t unmap_ns(int64_t ns) {
    switch (ns) {
        case VH_NS_HTML:   return LXB_NS_HTML;
        case VH_NS_SVG:    return LXB_NS_SVG;
        case VH_NS_MATHML: return LXB_NS_MATH;
        default:           return LXB_NS__UNDEF;
    }
}

static int64_t set_out(VhDoc *d, const lxb_char_t *p, size_t n) {
    d->out = (const char *) p;
    d->out_len = p ? (int64_t) n : 0;
    return p ? (int64_t) n : -1;
}

/* ------------------------------------------------------------ depth check */
typedef struct { lxb_dom_node_t *n; int64_t d; } Frame;

static lxb_dom_node_t *template_content(lxb_dom_node_t *n) {
    if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) return NULL;
    if (n->local_name != LXB_TAG_TEMPLATE || n->ns != LXB_NS_HTML) return NULL;
    lxb_html_template_element_t *t = lxb_html_interface_template(n);
    return t->content ? &t->content->node : NULL;
}

/* Deepest node below root, counting a template's content as one level below
   the template. Explicit stack: the input decides the depth. Returns -1 when
   the stack cannot grow, and stops early once past limit. */
static int64_t tree_depth(lxb_dom_node_t *root, int64_t limit) {
    size_t cap = 64, top = 0;
    Frame *st = malloc(cap * sizeof *st);
    if (!st) return -1;
    int64_t max = 0;
    st[top++] = (Frame){ root, 0 };
    while (top > 0) {
        Frame f = st[--top];
        if (f.d > max) max = f.d;
        if (max > limit) break;
        for (int pass = 0; pass < 2; pass++) {
            lxb_dom_node_t *c = pass == 0 ? f.n->first_child : template_content(f.n);
            if (pass == 1 && c) c = c->first_child;
            for (; c; c = c->next) {
                if (top == cap) {
                    Frame *g = realloc(st, cap * 2 * sizeof *st);
                    if (!g) { free(st); return -1; }
                    st = g; cap *= 2;
                }
                st[top++] = (Frame){ c, f.d + 1 };
            }
        }
    }
    free(st);
    return max;
}

static VhDoc *finish(VhDoc *d, int64_t max_depth) {
    if (d->status != VH_OK) return d;
    int64_t depth = tree_depth(d->root, max_depth);
    if (depth < 0) { d->status = VH_ERR_MEMORY; return d; }
    d->depth = depth;
    if (depth > max_depth) d->status = VH_ERR_DEPTH;
    return d;
}

static lxb_html_parser_t *new_parser(int64_t scripting) {
    lxb_html_parser_t *p = lxb_html_parser_create();
    if (!p) return NULL;
    if (lxb_html_parser_init(p) != LXB_STATUS_OK) {
        lxb_html_parser_destroy(p);
        return NULL;
    }
    lxb_html_parser_scripting_set(p, scripting != 0);
    return p;
}

/* ---------------------------------------------------------------- parsing */
/* Input goes to Lexbor in pieces, and the stack of open elements is read
   between them. That is what bounds the cost, not just the tree: every start
   tag walks the stack looking for an element in scope, so a parse of n nested
   elements is O(n^2) -- 40,000 <div>s took 17 s, and 4 MiB holds 800,000.
   Stopping once the stack passes max_depth keeps every walk under
   max_depth + one piece's worth of tags. Lexbor's chunk API is the one its
   streaming parse uses; html5lib_run checks a 1-byte piece gives the same
   trees. The exact depth is still measured afterwards (tree_depth). */
/* WHERE A PIECE ENDS. Lexbor 3.0.0 mis-tokenises a keyword split across two
   pieces: "<![CDA" + "TA[x]]>" makes the comment "[CDATAATA[x]]", and a
   doctype's "sYst" + "EM" loses the text after it (html5lib_run --chunk 7
   showed 12 cases). So a piece never ends at an arbitrary byte: it runs at
   least `chunk` bytes, then on to just before the next '<'. Every lookahead
   the tokenizer does -- "<!--", "<![CDATA[", "<!DOCTYPE", PUBLIC/SYSTEM,
   "</script", a character reference, "]]>", CR LF, a UTF-8 sequence -- holds
   no '<' after its first byte, so none can straddle such a cut. And every
   tag that deepens the tree starts with '<', so the depth check between
   pieces still bounds the stack by max_depth plus one piece's tags. */
static int64_t piece_end(const char *s, int64_t off, int64_t n, int64_t chunk) {
    int64_t at = off + chunk;
    if (at >= n) return n;
    const char *lt = memchr(s + at, '<', (size_t) (n - at));
    return lt ? (int64_t) (lt - s) : n;
}

static int64_t feed(lxb_html_parser_t *p, int frag, const char *s, int64_t n,
                    int64_t chunk, int64_t max_depth) {
    if (chunk <= 0) chunk = 4096;
    int64_t off = 0;
    while (off < n) {
        int64_t k = piece_end(s, off, n, chunk) - off;
        lxb_status_t st = frag
            ? lxb_html_parse_fragment_chunk_process(p, (const lxb_char_t *) s + off, (size_t) k)
            : lxb_html_parse_chunk_process(p, (const lxb_char_t *) s + off, (size_t) k);
        if (st != LXB_STATUS_OK) return VH_ERR_MEMORY;
        off += k;
        /* The stack holds the current node and its ancestors. A document's
           <html> is at depth 1, so the length is the current depth; a
           fragment's <html> root is depth 0, so it is one more. The stack can
           also shrink again inside one piece, which is why tree_depth still
           measures the finished tree. */
        if ((int64_t) p->tree->open_elements->length - frag > max_depth) return VH_ERR_DEPTH;
    }
    return VH_OK;
}

void *vh_parse(const char *s, int64_t n, int64_t scripting, int64_t max_depth, int64_t chunk) {
    VhDoc *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    lxb_html_parser_t *p = new_parser(scripting);
    if (!p) { d->status = VH_ERR_MEMORY; return d; }
    d->doc = lxb_html_parse_chunk_begin(p);
    if (!d->doc) { lxb_html_parser_destroy(p); d->status = VH_ERR_MEMORY; return d; }
    int64_t st = feed(p, 0, s, n, chunk, max_depth);
    if (st != VH_ERR_MEMORY && lxb_html_parse_chunk_end(p) != LXB_STATUS_OK) st = VH_ERR_MEMORY;
    lxb_html_parser_destroy(p);
    d->root = lxb_dom_interface_node(d->doc);
    d->status = st;
    return finish(d, max_depth);
}

void *vh_parse_fragment(const char *ctx, int64_t ctx_len, int64_t ctx_ns,
                        const char *s, int64_t n, int64_t scripting,
                        int64_t max_depth, int64_t chunk) {
    VhDoc *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    uintptr_t ns = unmap_ns(ctx_ns);
    const lexbor_shs_entry_t *e = ctx_len > 0
        ? lexbor_shs_entry_get_lower_static(lxb_tag_res_shs_data_default,
                                            (const lxb_char_t *) ctx, (size_t) ctx_len)
        : NULL;
    if (!e || ns == LXB_NS__UNDEF) { d->status = VH_ERR_CONTEXT; return d; }
    lxb_tag_id_t tag = ((const lxb_tag_data_t *) e->value)->tag_id;

    lxb_html_parser_t *p = new_parser(scripting);
    if (!p) { d->status = VH_ERR_MEMORY; return d; }
    if (lxb_html_parse_fragment_chunk_begin(p, NULL, tag, ns) != LXB_STATUS_OK || !p->root) {
        lxb_html_parser_destroy(p);
        d->status = VH_ERR_MEMORY;
        return d;
    }
    /* With no document given, the fragment gets a fresh one that is ours to
       free, on every path: a failed piece destroys the root but not it. */
    d->doc = lxb_html_interface_document(p->root->owner_document);
    int64_t st = feed(p, 1, s, n, chunk, max_depth);
    lxb_dom_node_t *root = NULL;
    if (st != VH_ERR_MEMORY) root = lxb_html_parse_fragment_chunk_end(p);
    lxb_html_parser_destroy(p);
    if (!root) { d->status = VH_ERR_MEMORY; return d; }
    d->root = root;
    d->status = st;
    return finish(d, max_depth);
}

void vh_free(void *h) {
    VhDoc *d = h;
    if (!d) return;
    if (d->doc) lxb_html_document_destroy(d->doc);
    free(d->buf);
    free(d);
}

int64_t vh_status(void *h) { return h ? ((VhDoc *) h)->status : VH_ERR_MEMORY; }
int64_t vh_depth(void *h)  { return h ? ((VhDoc *) h)->depth : 0; }
void   *vh_root(void *h)   { return h ? ((VhDoc *) h)->root : NULL; }
int64_t vh_available(void) { return 1; }

/* ------------------------------------------------------------------- tree */
void *vh_first_child(void *n) { return n ? ((lxb_dom_node_t *) n)->first_child : NULL; }
void *vh_last_child(void *n)  { return n ? ((lxb_dom_node_t *) n)->last_child : NULL; }
void *vh_next(void *n)        { return n ? ((lxb_dom_node_t *) n)->next : NULL; }
void *vh_prev(void *n)        { return n ? ((lxb_dom_node_t *) n)->prev : NULL; }
void *vh_parent(void *n)      { return n ? ((lxb_dom_node_t *) n)->parent : NULL; }
void *vh_template_content(void *n) { return n ? template_content(n) : NULL; }

int64_t vh_kind(void *n) { return n ? (int64_t) ((lxb_dom_node_t *) n)->type : 0; }

/* An element's namespace. Other nodes have none. */
int64_t vh_ns(void *n) {
    lxb_dom_node_t *x = n;
    if (!x || x->type != LXB_DOM_NODE_TYPE_ELEMENT) return VH_NS_NONE;
    return map_ns(x->ns);
}

/* An element's name as the DOM has it: "foreignObject", not Lexbor's
   lowercased local name. Elements the parser makes carry no prefix, so the
   qualified name is the local name. A doctype gives its name. */
int64_t vh_name(void *h, void *n) {
    VhDoc *d = h; lxb_dom_node_t *x = n; size_t len = 0;
    if (!d || !x) return -1;
    /* The call fills len, so it must run before len is read: never pass both
       as arguments of one call (C leaves their order unspecified). */
    const lxb_char_t *p;
    if (x->type == LXB_DOM_NODE_TYPE_ELEMENT)
        p = lxb_dom_element_qualified_name(lxb_dom_interface_element(x), &len);
    else if (x->type == LXB_DOM_NODE_TYPE_DOCUMENT_TYPE)
        p = lxb_dom_document_type_name(lxb_dom_interface_document_type(x), &len);
    else
        return -1;
    return set_out(d, p ? p : (const lxb_char_t *) "", p ? len : 0);
}

/* The data of a text, comment or CDATA node. */
int64_t vh_data(void *h, void *n) {
    VhDoc *d = h; lxb_dom_node_t *x = n;
    if (!d || !x) return -1;
    switch (x->type) {
        case LXB_DOM_NODE_TYPE_TEXT:
        case LXB_DOM_NODE_TYPE_COMMENT:
        case LXB_DOM_NODE_TYPE_CDATA_SECTION:
        case LXB_DOM_NODE_TYPE_PROCESSING_INSTRUCTION: {
            lxb_dom_character_data_t *c = lxb_dom_interface_character_data(x);
            return set_out(d, c->data.data ? c->data.data : (const lxb_char_t *) "",
                           c->data.length);
        }
        default: return -1;
    }
}

/* which: 1 public id, 2 system id. -1 when the node is not a doctype. */
int64_t vh_doctype_id(void *h, void *n, int64_t which) {
    VhDoc *d = h; lxb_dom_node_t *x = n; size_t len = 0;
    if (!d || !x || x->type != LXB_DOM_NODE_TYPE_DOCUMENT_TYPE) return -1;
    lxb_dom_document_type_t *t = lxb_dom_interface_document_type(x);
    const lxb_char_t *p = which == 1 ? lxb_dom_document_type_public_id(t, &len)
                                     : lxb_dom_document_type_system_id(t, &len);
    return set_out(d, p ? p : (const lxb_char_t *) "", p ? len : 0);
}

/* A buffer the shim owns, for text it builds. */
static int buf_put(VhDoc *d, const lxb_char_t *p, size_t n) {
    if (d->buf_len + n + 1 > d->buf_cap) {
        size_t cap = d->buf_cap ? d->buf_cap : 256;
        while (cap < d->buf_len + n + 1) cap *= 2;
        char *g = realloc(d->buf, cap);
        if (!g) return 0;
        d->buf = g; d->buf_cap = cap;
    }
    memcpy(d->buf + d->buf_len, p, n);
    d->buf_len += n;
    return 1;
}

static lxb_status_t ser_cb(const lxb_char_t *p, size_t n, void *ctx) {
    return buf_put(ctx, p, n) ? LXB_STATUS_OK : LXB_STATUS_ERROR_MEMORY_ALLOCATION;
}

/* The text of every text node below n, in order, template content excluded
   (the DOM's textContent). Iterative. */
int64_t vh_text_content(void *h, void *n) {
    VhDoc *d = h; lxb_dom_node_t *root = n;
    if (!d || !root) return -1;
    d->buf_len = 0;
    if (root->type == LXB_DOM_NODE_TYPE_TEXT || root->type == LXB_DOM_NODE_TYPE_CDATA_SECTION) {
        lxb_dom_character_data_t *c = lxb_dom_interface_character_data(root);
        if (!buf_put(d, c->data.data ? c->data.data : (const lxb_char_t *) "", c->data.length)) return -1;
        return set_out(d, (const lxb_char_t *) d->buf, d->buf_len);
    }
    lxb_dom_node_t *x = root->first_child;
    while (x) {
        if (x->type == LXB_DOM_NODE_TYPE_TEXT || x->type == LXB_DOM_NODE_TYPE_CDATA_SECTION) {
            lxb_dom_character_data_t *c = lxb_dom_interface_character_data(x);
            if (c->data.length && !buf_put(d, c->data.data, c->data.length)) return -1;
        }
        if (x->first_child) { x = x->first_child; continue; }
        while (x != root && !x->next) x = x->parent;
        if (x == root) break;
        x = x->next;
    }
    return set_out(d, (const lxb_char_t *) (d->buf ? d->buf : ""), d->buf_len);
}

/* ------------------------------------------------------------- attributes */
static lxb_dom_attr_t *attr_at(VhDoc *d, lxb_dom_node_t *x, int64_t i) {
    if (!x || x->type != LXB_DOM_NODE_TYPE_ELEMENT || i < 0) return NULL;
    lxb_dom_attr_t *a; int64_t k;
    if (d->cur_el == x && d->cur_a && i >= d->cur_i) { a = d->cur_a; k = d->cur_i; }
    else { a = lxb_dom_element_first_attribute(lxb_dom_interface_element(x)); k = 0; }
    while (a && k < i) { a = a->next; k++; }
    d->cur_el = a ? x : NULL; d->cur_a = a; d->cur_i = k;
    return a;
}

static void cursor_reset(VhDoc *d) { d->cur_el = NULL; d->cur_a = NULL; d->cur_i = 0; }

int64_t vh_attr_count(void *h, void *n) {
    lxb_dom_node_t *x = n;
    (void) h;
    if (!x || x->type != LXB_DOM_NODE_TYPE_ELEMENT) return 0;
    int64_t k = 0;
    for (lxb_dom_attr_t *a = lxb_dom_element_first_attribute(lxb_dom_interface_element(x)); a; a = a->next) k++;
    return k;
}

/* The attribute's namespace. Only the parser's adjusted foreign attributes
   (xlink:href, xml:lang, xmlns, xmlns:xlink) have one; Lexbor files the rest
   under their element's namespace, where the DOM says none. */
static int64_t attr_ns(lxb_dom_attr_t *a) {
    switch (a->node.ns) {
        case LXB_NS_XLINK: return VH_NS_XLINK;
        case LXB_NS_XML:   return VH_NS_XML;
        case LXB_NS_XMLNS: return VH_NS_XMLNS;
        default:           return VH_NS_NONE;
    }
}

int64_t vh_attr_ns(void *h, void *n, int64_t i) {
    lxb_dom_attr_t *a = h ? attr_at(h, n, i) : NULL;
    return a ? attr_ns(a) : -1;
}

/* The qualified name, as serialised: "viewBox", "xlink:href". */
int64_t vh_attr_name(void *h, void *n, int64_t i) {
    VhDoc *d = h; size_t len = 0;
    lxb_dom_attr_t *a = d ? attr_at(d, n, i) : NULL;
    if (!a) return -1;
    const lxb_char_t *q = lxb_dom_attr_qualified_name(a, &len);
    return set_out(d, q, len);
}

/* The local name: the qualified name after its prefix, if it has one. */
int64_t vh_attr_local(void *h, void *n, int64_t i) {
    VhDoc *d = h; size_t len = 0;
    lxb_dom_attr_t *a = d ? attr_at(d, n, i) : NULL;
    if (!a) return -1;
    const lxb_char_t *q = lxb_dom_attr_qualified_name(a, &len);
    if (q && a->node.prefix != 0) {
        for (size_t k = 0; k < len; k++)
            if (q[k] == ':') return set_out(d, q + k + 1, len - k - 1);
    }
    return set_out(d, q, len);
}

int64_t vh_attr_value(void *h, void *n, int64_t i) {
    VhDoc *d = h; size_t len = 0;
    lxb_dom_attr_t *a = d ? attr_at(d, n, i) : NULL;
    if (!a) return -1;
    const lxb_char_t *v = lxb_dom_attr_value(a, &len);
    return set_out(d, v ? v : (const lxb_char_t *) "", v ? len : 0);
}

/* By qualified name. HTML elements' names are ASCII-lowercased first, as the
   DOM's getAttribute does. -1 when absent. */
static size_t lower_name(lxb_dom_node_t *x, const char *name, int64_t len, lxb_char_t *out, size_t cap) {
    if (len <= 0 || (size_t) len >= cap) return 0;
    for (int64_t k = 0; k < len; k++) {
        lxb_char_t c = (lxb_char_t) name[k];
        if (x->ns == LXB_NS_HTML && c >= 'A' && c <= 'Z') c = (lxb_char_t) (c + 32);
        out[k] = c;
    }
    return (size_t) len;
}

int64_t vh_get_attr(void *h, void *n, const char *name, int64_t len) {
    VhDoc *d = h; lxb_dom_node_t *x = n;
    if (!d || !x || x->type != LXB_DOM_NODE_TYPE_ELEMENT) return -1;
    lxb_char_t nm[256];
    size_t nl = lower_name(x, name, len, nm, sizeof nm);
    if (!nl) return -1;
    lxb_dom_attr_t *a = lxb_dom_element_attr_by_name(lxb_dom_interface_element(x), nm, nl);
    if (!a) return -1;
    size_t vl = 0;
    const lxb_char_t *v = lxb_dom_attr_value(a, &vl);
    return set_out(d, v ? v : (const lxb_char_t *) "", v ? vl : 0);
}

/* A name the serialiser can write back without it reading as something else:
   ASCII letter or '_' first, then letters, digits, '_', '-', '.', ':'. The
   DOM's own rule is looser; looser is how a set name breaks out of its tag. */
static int name_ok(const lxb_char_t *p, size_t n) {
    if (n == 0) return 0;
    for (size_t k = 0; k < n; k++) {
        lxb_char_t c = p[k];
        int alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        int rest = (c >= '0' && c <= '9') || c == '-' || c == '.' || c == ':';
        if (!(alpha || (k > 0 && rest))) return 0;
    }
    return 1;
}

/* 1 set, 0 refused (not an element, or a name name_ok rejects). */
int64_t vh_set_attr(void *h, void *n, const char *name, int64_t nlen,
                    const char *value, int64_t vlen) {
    VhDoc *d = h; lxb_dom_node_t *x = n;
    if (!d || !x || x->type != LXB_DOM_NODE_TYPE_ELEMENT || vlen < 0) return 0;
    lxb_char_t nm[256];
    size_t nl = lower_name(x, name, nlen, nm, sizeof nm);
    if (!nl || !name_ok(nm, nl)) return 0;
    cursor_reset(d);
    lxb_dom_attr_t *a = lxb_dom_element_set_attribute(
        lxb_dom_interface_element(x), nm, nl, (const lxb_char_t *) value, (size_t) vlen);
    return a ? 1 : 0;
}

/* 1 removed, 0 there was none. */
int64_t vh_remove_attr(void *h, void *n, const char *name, int64_t len) {
    VhDoc *d = h; lxb_dom_node_t *x = n;
    if (!d || !x || x->type != LXB_DOM_NODE_TYPE_ELEMENT) return 0;
    lxb_char_t nm[256];
    size_t nl = lower_name(x, name, len, nm, sizeof nm);
    if (!nl) return 0;
    lxb_dom_element_t *e = lxb_dom_interface_element(x);
    if (!lxb_dom_element_attr_by_name(e, nm, nl)) return 0;
    cursor_reset(d);
    return lxb_dom_element_remove_attribute(e, nm, nl) == LXB_STATUS_OK ? 1 : 0;
}

/* Removes the index-th attribute, whatever its name looks like (a parsed
   name may hold bytes vh_remove_attr's lowercasing would change). */
int64_t vh_remove_attr_at(void *h, void *n, int64_t i) {
    VhDoc *d = h;
    lxb_dom_attr_t *a = d ? attr_at(d, n, i) : NULL;
    if (!a) return 0;
    cursor_reset(d);
    lxb_dom_element_t *e = lxb_dom_interface_element((lxb_dom_node_t *) n);
    if (lxb_dom_element_attr_remove(e, a) != LXB_STATUS_OK) return 0;
    lxb_dom_attr_interface_destroy(a);
    return 1;
}

/* ------------------------------------------------------------------ edits */
/* Detach. Never the document node, never the parse root. */
int64_t vh_remove(void *h, void *n) {
    VhDoc *d = h; lxb_dom_node_t *x = n;
    if (!d || !x || x == d->root || x->type == LXB_DOM_NODE_TYPE_DOCUMENT) return 0;
    if (!x->parent) return 0;
    cursor_reset(d);
    lxb_dom_node_remove(x);
    return 1;
}

/* Move the children up in place of n, then detach n. A template's content
   is not its children and goes with it. */
int64_t vh_unwrap(void *h, void *n) {
    VhDoc *d = h; lxb_dom_node_t *x = n;
    if (!d || !x || x == d->root || !x->parent) return 0;
    if (x->type != LXB_DOM_NODE_TYPE_ELEMENT) return 0;
    cursor_reset(d);
    lxb_dom_node_t *c;
    while ((c = x->first_child) != NULL) {
        lxb_dom_node_remove(c);
        lxb_dom_node_insert_before(x, c);
    }
    lxb_dom_node_remove(x);
    return 1;
}

/* ---------------------------------------------------------- serialisation */
/* outer != 0: n and its subtree; otherwise n's children. */
int64_t vh_serialize(void *h, void *n, int64_t outer) {
    VhDoc *d = h; lxb_dom_node_t *x = n;
    if (!d || !x) return -1;
    d->buf_len = 0;
    lxb_status_t st;
    if (outer) {
        st = lxb_html_serialize_tree_cb(x, ser_cb, d);
    } else {
        lxb_dom_node_t *t = template_content(x);
        st = lxb_html_serialize_deep_cb(t ? t : x, ser_cb, d);
    }
    if (st != LXB_STATUS_OK) return -1;
    return set_out(d, (const lxb_char_t *) (d->buf ? d->buf : ""), d->buf_len);
}

/* Copies the scratch slot into dst; returns the bytes copied. */
int64_t vh_take(void *h, void *dst, int64_t cap) {
    VhDoc *d = h;
    if (!d || !dst || cap <= 0 || !d->out) return 0;
    int64_t n = d->out_len < cap ? d->out_len : cap;
    memcpy(dst, d->out, (size_t) n);
    return n;
}

#else /* VT_NO_LIBC: no parser; each entry point's failure value */

void   *vh_parse(const char *s, int64_t n, int64_t a, int64_t b, int64_t c) { (void)s; (void)n; (void)a; (void)b; (void)c; return NULL; }
void   *vh_parse_fragment(const char *c, int64_t cl, int64_t cn, const char *s, int64_t n, int64_t a, int64_t b, int64_t k)
        { (void)c; (void)cl; (void)cn; (void)s; (void)n; (void)a; (void)b; (void)k; return NULL; }
void    vh_free(void *h) { (void)h; }
int64_t vh_status(void *h) { (void)h; return VH_ERR_UNAVAILABLE; }
int64_t vh_depth(void *h) { (void)h; return 0; }
void   *vh_root(void *h) { (void)h; return NULL; }
int64_t vh_available(void) { return 0; }
void   *vh_first_child(void *n) { (void)n; return NULL; }
void   *vh_last_child(void *n) { (void)n; return NULL; }
void   *vh_next(void *n) { (void)n; return NULL; }
void   *vh_prev(void *n) { (void)n; return NULL; }
void   *vh_parent(void *n) { (void)n; return NULL; }
void   *vh_template_content(void *n) { (void)n; return NULL; }
int64_t vh_kind(void *n) { (void)n; return 0; }
int64_t vh_ns(void *n) { (void)n; return VH_NS_NONE; }
int64_t vh_name(void *h, void *n) { (void)h; (void)n; return -1; }
int64_t vh_data(void *h, void *n) { (void)h; (void)n; return -1; }
int64_t vh_doctype_id(void *h, void *n, int64_t w) { (void)h; (void)n; (void)w; return -1; }
int64_t vh_text_content(void *h, void *n) { (void)h; (void)n; return -1; }
int64_t vh_attr_count(void *h, void *n) { (void)h; (void)n; return 0; }
int64_t vh_attr_ns(void *h, void *n, int64_t i) { (void)h; (void)n; (void)i; return -1; }
int64_t vh_attr_name(void *h, void *n, int64_t i) { (void)h; (void)n; (void)i; return -1; }
int64_t vh_attr_local(void *h, void *n, int64_t i) { (void)h; (void)n; (void)i; return -1; }
int64_t vh_attr_value(void *h, void *n, int64_t i) { (void)h; (void)n; (void)i; return -1; }
int64_t vh_get_attr(void *h, void *n, const char *s, int64_t l) { (void)h; (void)n; (void)s; (void)l; return -1; }
int64_t vh_set_attr(void *h, void *n, const char *a, int64_t al, const char *b, int64_t bl)
        { (void)h; (void)n; (void)a; (void)al; (void)b; (void)bl; return 0; }
int64_t vh_remove_attr(void *h, void *n, const char *s, int64_t l) { (void)h; (void)n; (void)s; (void)l; return 0; }
int64_t vh_remove_attr_at(void *h, void *n, int64_t i) { (void)h; (void)n; (void)i; return 0; }
int64_t vh_remove(void *h, void *n) { (void)h; (void)n; return 0; }
int64_t vh_unwrap(void *h, void *n) { (void)h; (void)n; return 0; }
int64_t vh_serialize(void *h, void *n, int64_t o) { (void)h; (void)n; (void)o; return -1; }
int64_t vh_take(void *h, void *d, int64_t c) { (void)h; (void)d; (void)c; return 0; }

#endif
