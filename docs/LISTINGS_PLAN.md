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
| npm `@prismio/mcp` | Ready, not published, so no MCP registry entry is possible yet |

## Do first, in this order

Rules read on each site or repository on 2026-12-22. Ready entries are in `../listings/submissions/`.

1. **Google Search Console and Bing Webmaster Tools.** Verify `prismio.org` as a domain property and
   submit the sitemaps of all five sites. Bing's index also feeds other search products. Nothing else
   on this page shows whether pages are indexed.
2. **Rosetta Code: 17 solutions.** Each compiled and ran on the 0.4 compiler. Post a few a day, and
   replace the category text with the description below.
3. **PLDB.** Pull request adding `concepts/prismio.scroll` to `breck7/pldb` (`pldb-prismio.scroll`). It
   merged four new languages in the week before this was checked.
4. **awesome-programming-languages** (`ChessMax`), which invites authors to promote their own language.
   One line under P after Priml, and raise the counts at the top and beside the P heading.
5. **MCP server**, in the order below.
6. **PyPI `prismio`.** Whether the name is free has not been checked.
7. **Context7.** Submit the repository or `https://docs.prismio.org/llms.txt` at context7.com/add-library.
8. **Wikidata.** Merge the duplicate version, add the missing statements, cite the release notes.

## The MCP server

| Order | Place | What it takes |
|---|---|---|
| 1 | npm, then the official MCP registry | `../mcp/RELEASING.md`. Other directories read the registry |
| 2 | Claude plugin directory | `claude.ai/directory/manage`, **Plugin bundle**, repository `prismio-lang/mcp`, path `plugin`. Needs a paid Claude plan. Local servers are accepted only inside a plugin. The pinned `npx` command may be refused for an organization without Verified status; **Validate** in the portal says so before anything is sent |
| 3 | Glama | It lists public GitHub repositories; use **Add Server** if ours is not found. `glama.json` lets `saksham1319` claim it |
| 4 | awesome-mcp-servers (`punkpeye`) | `awesome-mcp-servers.md`, under Developer Tools. The pull request is refused without a link from our README to the Glama page, so Glama comes first |
| 5 | Cline marketplace | An issue: `cline-marketplace-issue.md` and `cline-logo-400.png`. First have Cline install it from the README alone; the form asks. It weighs adoption, and the repository was last pushed in June 2025 |
| 6 | Cursor directory | Its page could not be read by a script. Look at cursor.directory in a browser |

Not these: **Docker's MCP registry** is archived. **Smithery** closed its accounts and publishing on
2026-10-31. **mcp.so** sells listings from $69; do not pay for one. **PulseMCP** is reported to have
paused submissions and to read the official registry; its site refused the check.

## Later, when it can succeed

- **proglangdesign.net** (`proglangdesign/proglangdesign.github.io`). It lists languages from people
  active in its community (r/ProgrammingLanguages, its Discord or Libera.Chat) and closed two entries
  from strangers this autumn. Take part and show Prismio there first, then name that post in the
  pull request. The entry is below.
- **hello-world** (`leachim6`). Authors may not add their own language without several independent sources.
- **Sample Programs** (`TheRenegadeCoder/sample-programs`). Needs a public Docker image of the compiler
  to run its tests, and an issue for each program. There is no image yet.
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
