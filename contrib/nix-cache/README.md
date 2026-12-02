# nix binary cache on Tigris S3

A shared [nix binary cache](https://nix.dev/manual/nix/latest/store/types/s3-binary-cache-store) for
this fork's from-scratch `fdbserver` / `libfdb_c` derivations. A cold `fdbserver` build compiles ~702
translation units (~40 min); this cache lets a store path built once (in CI or on any dev box) be
pulled everywhere for the same derivation hash, so the repeated cold builds stop once the source
settles.

The cache is **just an S3 bucket** — a [Tigris](https://www.tigrisdata.com/) bucket provisioned
through Fly. nix reads and writes it natively over `s3://`, so there is **no server, no machine, no
volume** — nothing to deploy, run, or shut down. Idle cost is Tigris storage only (pennies for a few
GB), with no compute.

This does **not** weaken the BUGGIFY determinism gate. Nix content-addressing makes a cached path
byte-identical to a local build of the same derivation, and the gate re-runs the simulation on that
binary regardless of where it came from.

- Bucket: `hidama-fdb`
- Endpoint: `https://fly.storage.tigris.dev`
- Substituter URL: `s3://hidama-fdb?endpoint=https://fly.storage.tigris.dev&region=auto`
- Signing key name: `hidama-fdb-1`
- Public key (non-secret, in `flake.nix`): `hidama-fdb-1:lPmkB1MAG1+RejBB0EROli8vxyMd7cme4ZWP4Rtwh8o=`

## One-time setup (owner — needs Fly auth)

A non-interactive Fly token was not available in this environment, so the bucket was not created here.
Create it with:

```sh
fly storage create hidama-fdb
```

Fly provisions a Tigris bucket and prints the S3 credentials **once**: `AWS_ACCESS_KEY_ID`,
`AWS_SECRET_ACCESS_KEY`, `AWS_ENDPOINT_URL_S3` (= `https://fly.storage.tigris.dev`), `BUCKET_NAME`.
Two notes:

- If Tigris cannot grant the exact name `hidama-fdb` (bucket names are global), Fly assigns a
  different `BUCKET_NAME`. If so, update the bucket in `flake.nix` `nixConfig`, in
  `.github/workflows/nix.yml`, and in this file to match.
- Store the printed access key + secret in OpenBao alongside the signing key (next section).

## Where the key material lives (already stored)

OpenBao, `secret/agents-own/windows-c793aa.agents.weftspun/nix-cache-tigris-hidama-fdb`:

| Field | What |
|-------|------|
| `signing_private_key` | the `nix store sign` private key (`hidama-fdb-1:…`) — **secret** |
| `public_key` | `hidama-fdb-1:lPmkB1MAG1+RejBB0EROli8vxyMd7cme4ZWP4Rtwh8o=` (non-secret; already in the flake) |
| `bucket`, `endpoint`, `substituter` | the coordinates above |

Add the Tigris creds there after `fly storage create`:

```sh
bao-fdb kv patch secret/agents-own/windows-c793aa.agents.weftspun/nix-cache-tigris-hidama-fdb \
  aws_access_key_id="<from fly>" aws_secret_access_key="<from fly>"
```

## CI (GitHub Actions)

`.github/workflows/nix.yml` signs the release build and `nix copy`s it to the bucket, and the flake's
substituter pulls it on later runs. Set these repo Actions secrets (Settings → Secrets and variables
→ Actions); the cache steps skip cleanly when any is unset:

| Secret | Value |
|--------|-------|
| `AWS_ACCESS_KEY_ID` | Tigris access key from `fly storage create` |
| `AWS_SECRET_ACCESS_KEY` | Tigris secret from `fly storage create` |
| `NIX_CACHE_SIGNING_KEY` | the `signing_private_key` from OpenBao (used by `nix store sign`) |

## Local WSL wiring

```sh
# Tigris S3 credentials (nix uses the standard AWS env vars / ~/.aws for s3://).
export AWS_ACCESS_KEY_ID="$(bao-fdb kv get -field=aws_access_key_id \
  secret/agents-own/windows-c793aa.agents.weftspun/nix-cache-tigris-hidama-fdb)"
export AWS_SECRET_ACCESS_KEY="$(bao-fdb kv get -field=aws_secret_access_key \
  secret/agents-own/windows-c793aa.agents.weftspun/nix-cache-tigris-hidama-fdb)"

SUB='s3://hidama-fdb?endpoint=https://fly.storage.tigris.dev&region=auto'

# Pull: the flake's nixConfig already offers this substituter inside the repo (accept with
# --accept-flake-config). Outside the repo, pass it explicitly:
nix build .#fdbserver --accept-flake-config
#   or:  nix build .#fdbserver --substituters "$SUB" \
#          --trusted-public-keys 'hidama-fdb-1:lPmkB1MAG1+RejBB0EROli8vxyMd7cme4ZWP4Rtwh8o='

# Push (sign, then copy to the bucket). The private key comes from OpenBao:
KEYFILE="$(mktemp)"; bao-fdb kv get -field=signing_private_key \
  secret/agents-own/windows-c793aa.agents.weftspun/nix-cache-tigris-hidama-fdb > "$KEYFILE"
nix store sign -k "$KEYFILE" -r ./result
nix copy --to "$SUB" ./result
rm -f "$KEYFILE"
```

## Round-trip check (after the bucket exists)

No heavy build needed — sign and push an already-built path, then pull it into a scratch store:

```sh
P=$(nix build --no-link --print-out-paths nixpkgs#hello)
nix store sign -k "$KEYFILE" -r "$P" && nix copy --to "$SUB" "$P"
nix copy --from "$SUB" "$P" --to "$(mktemp -d)/store"   # fetched from Tigris
```
