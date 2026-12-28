# Inspect ordinary workspace names

AIRPL implements a flat-workspace subset of [Name Classification](https://docs.dyalog.com/20.0/language-reference-guide/system-functions/nc/) and [Name List](https://docs.dyalog.com/20.0/language-reference-guide/system-functions/nl/). These are read-only queries; neither executes or loads a named object.

- `⎕NC 'word'` returns a length-one vector: 0 if undefined, 2 for an array, 3 for a function, or ¯1 for an invalid ASCII name. A character matrix supplies one padded name per row. An enclosed name or vector of enclosed names returns detailed classes: 2.1 for an array, 3.2 for a dfn, 3.3 for a primitive, derived function or train.
- Dfn locals shadow matching workspace names. `⎕NC '#.word'` explicitly queries the root workspace without consulting the local frame. Names are case-sensitive; the two quad function spellings are case-insensitive.
- `⎕NL 2 3` returns the sorted names as a blank-padded character matrix. `'AB' ⎕NL 2` filters by first character. If any selector is negative the result is a vector of character vectors. Selectors supported here: 2, 2.1, 3, 3.2, 3.3, and their negatives.
- These operations cover ordinary ASCII names. System/glyph names, deeper namespace paths, object members, Unicode identifiers, and imported names are not implemented. Root-qualified queries do not create first-class namespaces. Neither vecdb nor Jarvis runs as a result of these two functions.
