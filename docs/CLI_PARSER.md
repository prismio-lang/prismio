# Native CLI parser

`src/common/arg_parser.psm` provides the compiler's native argument cursor and
option matcher. An application declares `CliOptionSpec` values, creates an
`argParser(startIndex, options)`, and uses `optionId(context)` to dispatch the
current token. The context is a name surrounded by `|` in the declaration's
`contexts` field, for example `|build|run|`. One option can be shared by
several commands, and separate declarations can share an ID to add aliases.

The option's form controls recognition:

- `EXACT`: the name alone, including flags whose value is a following argument.
- `SPACE_OR_EQUALS`: the name alone or `name=value`.
- `EQUALS`: only `name=value`.
- `PREFIX`: the name and anything following it, as for `-O0`.

`syntax` and `description` are used by `argOptionsHelp`; `developer` hides an
option from ordinary help. `valueArity` records how many following arguments a
bare option consumes. The compiler uses it when scanning for help so a value
such as `--help` is not mistaken for a help request. `sourceArity` is the
compiler's separate source-routing rule: it records how many following words to
skip when looking for a `.psm` source, independent of command mode.

After matching, handlers use `consumeOptionValue`, `consumeValue`,
`consumeEqValue`, or `requireValues` and retain their own semantic validation
and diagnostic codes. The cursor views `process.args`; consumed values are
owned. Unknown options return an empty ID, leaving each command to report the
appropriate error. The caller handles `--` according to its command's forwarding
rules.

`src/common/cli.psm` declares Prismio's commands and options and renders the
global and command help from those declarations. When adding an option, update
its declaration and the handler together; specify its contexts, accepted form,
value arity, visibility, and help. Add coverage for the accepted spellings,
missing or malformed values, and interactions with positional arguments.
