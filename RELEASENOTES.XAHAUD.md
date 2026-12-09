# PQSignatures (unreleased, amendment, DefaultNo)

Adds post-quantum co-signatures. A signature is either classical alone (L, as
today) or classical plus post-quantum (LR); there is no post-quantum-only
signature, and no address, account, regular key or signer list changes. The
post-quantum scheme is UOV OV(256,119,45) with compressed public keys (NIST
additional-signatures round 3 candidate; pqov round-3 parameters). Everything
is gated behind the `PQSignatures` amendment.

- No transaction field is added. L and R are Left and Right: the
  post-quantum part is appended to the existing field.
  - `TxnSignature` is the classical signature, or the classical signature
    followed by the 135-byte post-quantum signature.
  - `SigningPubKey` is the 33-byte classical key, or, to bind a post-quantum
    key, the classical key followed by one type byte and the 46,591-byte key.
  - The same holds for the two fields of each `Signers` entry.
  - A transaction is at most 1 MB, so it can carry about 20 post-quantum
    keys however many signers it has. A signer list with more signers than
    that binds its keys over several transactions; a signer whose key is
    bound no longer carries it.
- The post-quantum key signs the four bytes `PQS\0` (`HashPrefix::pqSign`),
  then the bytes the classical key signed, then the classical signature. A
  multi-signer that carries its post-quantum key signs over it: the key
  (type byte and key) is appended to the bytes its classical key signs.
- New ledger object type `PublicKey` (`ltPUBLIC_KEY`, 0x004B). A binding is
  two objects, both named after the address of the classical signing key: a
  small record at `keylet::pqPublicKey` holding the SHA-512Half of the key
  (`PQKeyHash`), and the key itself at `keylet::pqPublicKeyData`
  (`PQPublicKey`, never copied into metadata). They are created by the first
  applied transaction in which that classical key signs with its
  post-quantum key appended to `SigningPubKey`, and cost that transaction
  one extra drop per byte stored (46,592; load-scaled; charged on `tes` and
  on a `tec` whose fee is paid in full). No owner directory, no reserve.
- Once the binding exists, a signature by that classical key is refused
  unless it is LR: as master key, as regular key and as a multi-signer, for
  every account that names it.
- The binding is removed only by an `AccountSet` with `SetFlag` 18
  (`asfRemovePQKey`), single-signed LR. It removes the binding of the key
  that signed.
- Signatures are held to the bindings at ingress, against the open ledger,
  and, authoritatively, in preclaim against the applying view. A transaction
  the open ledger refuses on those grounds is dropped, not relayed and not
  remembered as bad; submitted over RPC it gets `tefBAD_AUTH`
  (`tefBAD_SIGNATURE` if multi-signed), as it does from preclaim.
- An `Import` cannot create a binding, and its signers are held to theirs. A
  JsonTx is classical only, so a bound key cannot sign one.
- Hook API: `util_verify` accepts a post-quantum key (type and key) or the
  20-byte AccountID of a classical key (meaning its bound key);
  `util_keylet` adds `PQ_PUBLIC_KEY` (38). `otxn_field` of `SigningPubKey`
  returns the longer form on a binding transaction. `ledger_entry` adds
  `pq_public_key`.
- `sign`, `submit` (sign-and-submit) and `sign_for` accept `pq`, `pq_seed`
  and `pq_bind`. By convention the post-quantum key is derived from the same
  family seed as the classical key. `pq_seed` is masked in logs and echoed
  requests like the other secrets.
- New optional `[pq_key_cache]` stanza for the node's file of expanded
  post-quantum keys; see `cfg/xahaud-example.cfg`.
- Validator keys, manifests, validations and proposals are unchanged
  (classical) in this release, as are payment channel claims.
- Builds pqov (`external/pqov`; the upstream sources come from a Conan
  recipe, pinned by hash) in a portable and an AVX2 (x86-64) variant, selected
  at run time. Existing build directories need
  `conan export external/pqov --user xahaud --channel stable` once.

# Release Notes

This document contains the release notes for `xahaud`, the reference server implementation of the Xahau protocol. To learn more about how to build, run or update a `xahaud` server, visit https://docs.xahau.network/infrastructure/peering/connect-to-xahau-mainnet

Have new ideas? Need help with setting up your node? [Please open an issue here](https://github.com/xahau/xahaud/issues/new/choose).

# Introducing Xahau version 2023.10.30-release+443

Version 2023.10.30-release+443 of `xahaud`, the reference server implementation of the Xahau protocol, is now available at [Build Server](https://build.xahau.tech/).

[Download Release Binary](https://build.xahau.tech/2023.10.30-release%2B443)

[Sign Up for Future Release Announcements](https://groups.google.com/g/xahau-server)

<!-- BREAK -->

## Action Required

New amendments are now open for voting according to Xahau's [amendment process](https://docs.xahau.network/features/amendments), which enables protocol changes following five days of >80% support from trusted validators.

If you operate a Xahau server, upgrade to version 2023.10.30-release+443 by October 31 to ensure service continuity. The exact time that protocol changes take effect depends on the voting decisions of the decentralized network.


## Install / Upgrade

On supported platforms, see the [instructions on installing or updating `xahaud`](https://docs.xahau.network/infrastructure/peering/connect-to-xahau-mainnet).


## New Amendments

- **`Hooks`**: This amendment activates hooks and the hook API in the Xahau network, allowing custom logic to be executed on the ledger in response to transactions.

- **`BalanceRewards`**: This amendment enables `ClaimReward` and `GenesisMint` transactions, facilitating balance rewards to be paid in XAH, the Xahau network's native currency.

- **`PaychanAndEscrowForTokens`**: This amendment allows the use of IOU tokens for PaymentChannels and Escrow transactions, enhancing flexibility and functionality.

- **`URIToken`**: This amendment activates URITokens, which are non-fungible, hook-friendly tokens in the Xahau network.

- **`Import`**: This amendment enables the Import transaction for B2M xpop processing, allowing transactions to be imported from another network or system.

- **`XahauGenesis`**: This amendment activates the genesis amendment for the initial distribution of XAH and the establishment of the governance game.

- **`HooksUpdate1`**: This amendment extends the hooks API to include Xpop functionality, enabling more complex transactions involving Xpop.

## Changelog

### New Features and Improvements

- **Server Definitions**: The new feature introduces a `server_definitions` endpoint. This endpoint is designed to return a JSON object that contains the definitions of various types, fields, and transaction results used in the Xahau protocol.

This feature enhances the functionality of the system by providing an efficient way to fetch and verify the current definitions used in the Ripple protocol.

### GitHub

The public source code repository for `xahaud` is hosted on GitHub at <https://github.com/xahau/xahaud>.

We welcome all contributions and invite everyone to join the community of Xahau developers to help build the Internet of Value.

### Credits

The following people contributed directly to this release:

- Nikolaos D. Bougalis <nikb@bougalis.net>
- Wietse Wind <wietse@xrpl-labs.com>
- Richard Holland <richard@xrpl-labs.com>
- Denis Angell <denis@xrpl-labs.com>

Bug Bounties and Responsible Disclosures:
We welcome reviews of the rippled code and urge researchers to
responsibly disclose any issues they may find.

To report a bug, please send a detailed report to:

    bugs@xahau.network
