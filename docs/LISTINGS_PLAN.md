# Listings plan

Where Prismio should be listed so that people, search engines and assistants find the same true
facts about it. Checked 2026-12-22. Nothing here has been submitted; each entry goes in after v0.4.0
is out. Paste-ready Rosetta Code text is in `../listings/rosetta-paste/`.

## State today

| Place | State |
|---|---|
| Web search for "Prismio programming language" | One Hashnode post; none of our own sites in the results of the one engine tried |
| Rosetta Code category | Exists, with **no solutions**, and says "memory safety", which the README no longer claims |
| Wikidata Q141648085 | Exists; 0.1.0 is entered twice; no inception, file extension, operating system or paradigm; most statements have no reference |
| PLDB, Wikipedia, Context7 | No entry |
| npm `@prismio/mcp` | Not published, so no MCP registry entry is possible yet |

## Do first, in this order

1. **Google Search Console and Bing Webmaster Tools.** Verify `prismio.org` as a domain property and
   submit the sitemaps of all five sites. Bing's index also feeds other search products. Nothing else
   on this page shows whether pages are indexed.
2. **Rosetta Code: 17 solutions.** Each compiled and ran on the 0.4 compiler. Post a few a day, and
   replace the category text with the description below.
3. **npm, then the MCP registry.** `npm publish` in `../mcp`, then `mcp-publisher publish` with its
   `server.json`. The registry checks that `mcpName` in the published package matches.
4. **PyPI `prismio`.** Whether the name is free has not been checked.
5. **PLDB.** Pull request adding `concepts/prismio.scroll` to `breck7/pldb` (entry below).
6. **proglangdesign.net.** Pull request to `jeaye/proglangdesign.github.io`, `_data/projects.yml`.
7. **awesome-programming-languages** (`ChessMax`), which invites authors to promote their own language.
8. **Context7.** Submit the repository or `https://docs.prismio.org/llms.txt` at context7.com/add-library.
9. **Sample Programs** (`TheRenegadeCoder/sample-programs`) and **hello-world** (`leachim6`): small pull requests.
10. **Wikidata.** Merge the duplicate version, add the missing statements, cite the release notes.

## Later, when it can succeed

- **Compiler Explorer.** The most valuable listing: people try Prismio without installing it. It needs
  a language definition, an editor mode, a compiler class and a Linux x64 build. Open an issue first.
- **plb2** (`attractivechaos`). "Pull requests are welcomed", but last pushed 2025-01-30.
- **GitHub Linguist.** Do not submit. It asks for 2,000 `.psm` files indexed in the last year, spread
  over many owners with ours filtered out, and closes pull requests for new languages.
- **Wikipedia.** Do not write one. It needs in-depth coverage by independent sources, and a deleted
  article makes the next attempt harder. Independent articles come first.
- **Homebrew core.** Refused for notability; try again when the numbers have changed.

## What earns citations

Assistants repeat what several independent pages agree on, so the lasting work is other people
writing about Prismio. The strongest candidates: the Python guide with reproducible timings, a post
about the benchmarks Prismio loses, and a measured account of assistants writing a language they have
never seen. Never buy links, post reviews of our own, or edit in claims that a source does not state.

## Text to use everywhere

One line: *Prismio is a statically typed language that compiles to native code through LLVM. Its
compiler chooses how each allocation is managed and can explain the choice.*

Do not write "memory-safe", "zero-cost", "faster than Rust" or "production-ready".

`concepts/prismio.scroll` for PLDB:

```
../code/conceptPage.scroll

id prismio
name Prismio
appeared 2026
creators Saksham Jaiswal
tags pl
website https://prismio.org
documentation https://docs.prismio.org
description Prismio is a statically typed language that compiles to native code through LLVM. Its compiler chooses how each allocation is managed and can explain the choice.
fileExtensions psm
isOpenSource true
rosettaCode https://rosettacode.org/wiki/Category:Prismio

example
 import std.io
 
 fn main() {
     println("Hello world!")
 }
```

`_data/projects.yml` for proglangdesign.net:

```yaml
Prismio:
  website: https://prismio.org
  github: prismio-lang/prismio
  author: Saksham Jaiswal
  summary: >
    Compiles through LLVM; the compiler picks how each allocation is managed
    and can explain why.
```
