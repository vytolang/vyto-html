# vyto-html

An HTML5 parser for [Vyto](https://github.com/vytolang/vyto): parse, walk,
edit and serialise HTML the way a browser does.

The parser is [Lexbor](https://github.com/lexbor/lexbor) 3.0.0 (Apache-2.0,
C99), vendored and compiled in. It implements the WHATWG tree-construction
algorithm, so the tree you get is the one a browser builds from the same bytes,
error recovery included. A sanitiser needs exactly that property: one that
reads markup differently from the browser can be bypassed (mutation XSS). A
regex or a tag stripper cannot give it.

## Install

```sh
vytopack install --url=https://github.com/vytolang/vyto-html --rev=v0.1.0
```

Or clone it as `vyto-html` beside your other packages and pass that directory
with `--modpath`. **The directory must be named `vyto-html`**, because imports
resolve by directory name.

## Use

```vyto
import { html_parse_fragment, html_parse, html_options, NODE_ELEMENT, NS_HTML } from "vyto-html/html";

let d = html_parse_fragment("<p>Hi <b>there</p>");     // innerHTML of a <body>
let root = d.root();                                   // null when refused: see d.error
if (root != null) {
    let n = root.first_child();
    while (n != null) {
        let el = n;
        if (el.kind() == NODE_ELEMENT && el.ns() == NS_HTML) {
            print(el.tag());                           // "p"
            let _ = el.set_attr("class", "lead");
        }
        n = el.next();
    }
    print(root.inner_html());   // <p class="lead">Hi <b>there</b></p>
}

let page = html_parse("<!doctype html><title>t</title><p>x");   // a whole document
let cell = html_parse_fragment("<td>x", "tr");                  // context changes the rules
```

| | |
|---|---|
| `html_parse(src, o?)` | a whole document: `#document`, doctype, `<html>` |
| `html_parse_fragment(src, context = "body", o?)` | as `context.innerHTML = src` |
| `HtmlDocument` | `ok()`, `error`, `root()`, `depth()`, `html()` |
| `HtmlNode` | `kind()` `tag()` `ns()` `text()` `text_content()`; `first_child()` `last_child()` `next()` `prev()` `parent()` `template_content()`; `attr_count()` `attr_name(i)` `attr_local(i)` `attr_value(i)` `attr_ns(i)` `attr(name)` `has_attr(name)`; `set_attr` `remove_attr` `remove_attr_at`; `remove()` `unwrap()`; `inner_html()` `outer_html()` |
| `html_options()` | `.scripting(b)` `.max_bytes(n)` `.max_depth(n)` `.context_ns(ns)` `.chunk_bytes(n)` |

Names are the DOM's. `tag()` is `"foreignObject"`, not Lexbor's lowercased
`"foreignobject"`. An attribute's namespace is `NS_NONE` unless the parser
adjusted it (`xlink:href`, `xml:lang`, `xmlns`). A `<template>`'s children are
in `template_content()`, not under the element.

**Lifetime.** A node handle keeps its document alive. `remove()` and
`unwrap()` detach and never free, so a handle to a removed node stays valid.
Attributes are reached by index and never handed out as objects, because
removing one frees it.

**`set_attr` refuses names that are not plain**: an ASCII letter or `_`, then
letters, digits, `_ - . :`. A looser name could change the markup around it
when serialised. A value is always escaped.

## Limits

| | default | why |
|---|---|---|
| `max_bytes` | 4 MiB | larger input is refused before parsing |
| `max_depth` | 512 | the depth at which Chromium's parser stops nesting. It also bounds the **time**: tree construction walks the stack of open elements on every start tag, so nesting costs quadratic time (40,000 nested `<div>`s take 17 s in Lexbor). The parse stops as soon as the stack passes the limit, and 800,000 nested tags are refused in under 2 s |

Input is fed to Lexbor in pieces (`chunk_bytes`, 4096), with the depth checked
between them. A piece always ends just before a `<`. Lexbor 3.0.0
mis-tokenises a keyword split across two pieces (`<![CDA` + `TA[x]]>`), and no
lookahead contains a `<` after its first byte, so a cut there is invisible to
it. The conformance run checks that piece sizes 1 and 7 give the same trees.

Input is taken as UTF-8 and not validated. Check `utf8_valid`
(`vyto/util/text`) before handing output to a browser.

Under `--freestanding` there is no parser: `html_available()` is false and
every parse is refused. The package still links.

## Cost

Measured 2026-12-29, x86-64 Linux, gcc, 8 cores:

| | |
|---|---|
| cold build (every object, `--release`) | 4.1 s wall, 17 s CPU for 162 C files |
| warm build | 0.09 s release, 0.7 s debug |
| added to a stripped `--release` exe | 940 KB: 380 KB code, 565 KB tables |
| added RSS per process | 1.2 MB, about 800 KB of it Lexbor's pointer tables relocated at load (the named character references alone are 473 KB) |

## Conformance

`tests/html5lib_run.vt` runs the HTML tree-construction tests (html5lib's,
now maintained in web-platform-tests; pinned in `tests/html5lib/wpt.commit`).
It parses every case, prints the tree in the tests' format and compares it:
**3,705 of 3,898 pass**. The 193 that do not are listed by name, with their
cause, in `tests/html5lib/known-failures.txt`:

- **167 are processing instructions.** The 2025 spec change parses `<?x ...>`
  as a node of its own; Lexbor 3.0.0 still makes it a bogus comment. Both end
  it at the first `>`.
- **26 are older corners**: frameset-ok after U+FFFD in foreign content,
  `<form>` inside template content, and one adoption-agency case.

The run fails on any other failure, **and** on a listed case that passes, so
the list stays exact. The four `scripted_*.dat` files need a script engine and
are skipped.

## Tests

```sh
make test         # VYTOC=/path/to/vytoc if it is not on PATH
make test-wine    # also windows-x64 under Wine
```

What they cover:

- **Vendored trees:** both are byte-identical to their pinned sources
  (`--verify`).
- **API:** 90 checks by value.
- **Conformance:** whole input, and in pieces of 1 and 7 bytes.
- **Handles:** objstats, so no handle outlives its use.
- **Memory:** the API checks and the conformance run under ASan and UBSan,
  leaks included.
- **Freestanding:** the archive has no Lexbor and no libc symbols, read with
  `nm`.
- **Wine:** the conformance run and the API checks built for Windows.

## Updating Lexbor

```sh
sh html/native/refresh-lexbor.sh 3.0.1      # fetch, check the closure, re-vendor, rewrite the wrappers
sh html/native/refresh-lexbor.sh --dry-run  # report what would change
```

Never edit `html/native/src/lexbor/`; `--verify` fails on any change there.
Local changes go in `html_shim.c` or the generated wrappers.

Before committing a new version:

1. Build upstream untrimmed and run its own tests.
2. Run `make test-wine`.
3. Re-read every line of `known-failures.txt` that moved.

The package has a sanitiser as a consumer, so a parser regression is a
security regression.

## Licence

- **vyto-html's own code:** MIT (`LICENSE`).
- **Lexbor:** Apache-2.0. `html/native/src/lexbor/LICENSE` and `NOTICE` ship
  with the tree and must stay with it.
- **The conformance data:** BSD-3-Clause, originally MIT
  (`tests/html5lib/LICENSE.md`).
