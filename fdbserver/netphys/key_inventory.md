# netphys key inventory

`key_inventory.tsv` lists every key that netphysd and its tools build, one row per (builder, tag). It is
the input to Step 3b of V-Sekai-fire/hidama-fdb#115, which moves this state into relations of the store
that Step 3a defines. It lists what exists on `main` only; relation ids and headings belong to hidama-fdb's
Lean spec.

## Columns

| Column | Meaning |
|--------|---------|
| `builder` | The function that builds the key: `authKey`, `posAuthKey`, `nodeKey`, `encodeTuple` or `foldChunks`. `keys::authKey` and `detail::authKey` are one builder, because the second forwards to the first. |
| `tag` | A number for the authority builders, the first string element for the tuple builders. Together with `builder` this is the row's identity. |
| `tag_name` | The constant that names the tag where one exists. The checker resolves it, but never compares it. |
| `key_shape`, `value_shape`, `codec` | The bytes, and the functions that encode and decode them. |
| `writers`, `readers` | Functions, never files or lines. A `clear` counts as a write. |
| `relation` | The relation the row becomes, by the name `#115` uses. `none in #115's list` marks a key with no relation named yet. |
| `step` | `3b` for netphysd's own state, `3a` for the evaluator's keyspaces, which the store from Step 3a replaces. |

## The gate

`.github/scripts/check_netphys_key_inventory.py` runs in the `netphys-tools` job. It finds every call of
a builder under `fdbserver/netphys` (comments skipped), resolves the tag through the `constexpr` constants,
and compares the (builder, tag) pairs with the main section of the inventory. It fails on:

- `UNLISTED`: code builds a pair the inventory does not list;
- `STALE`: the inventory lists a pair that no call builds;
- `UNRESOLVED`: a tag is neither a number nor a known constant, so the gate cannot tell which key it is.

A forwarding parameter named `p_...` is not a key and is skipped. `--self-test` runs the checker over a
planted fixture first and fails unless the planted builders are flagged.

To add a key, add its row. To remove one, delete its row in the same pull request.

## Pending section

Rows after the `#section pending` line are keys of an open pull request, not of `main`. The checker does not
read them. When that pull request merges, move its rows above the line.
