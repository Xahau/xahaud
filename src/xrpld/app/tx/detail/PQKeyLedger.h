//------------------------------------------------------------------------------
/*
    This file is part of xahaud: https://github.com/Xahau/xahaud
    Copyright (c) 2026 XRPL Labs

    Permission to use, copy, modify, and/or distribute this software for any
    purpose  with  or without fee is hereby granted, provided that the above
    copyright notice and this permission notice appear in all copies.

    THE  SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
    WITH  REGARD  TO  THIS  SOFTWARE  INCLUDING  ALL  IMPLIED  WARRANTIES  OF
    MERCHANTABILITY  AND  FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
    ANY  SPECIAL ,  DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
    WHATSOEVER  RESULTING  FROM  LOSS  OF USE, DATA OR PROFITS, WHETHER IN AN
    ACTION  OF  CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
    OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
*/
//==============================================================================

#ifndef RIPPLE_TX_PQKEYLEDGER_H_INCLUDED
#define RIPPLE_TX_PQKEYLEDGER_H_INCLUDED

#include <xrpld/ledger/ApplyView.h>
#include <xrpld/ledger/ReadView.h>
#include <xrpl/basics/BasicConfig.h>
#include <xrpl/basics/Blob.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/PQPublicKey.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>

#include <cstdint>
#include <memory>
#include <optional>

namespace ripple {

class PQKeyFile;

/** Post-quantum keys in the ledger (featurePQSignatures).

    A binding is two ltPUBLIC_KEY objects named after the AccountID of a
    classical signing key: a small binding record holding the fingerprint of
    the key (keylet::pqPublicKey), and the key record holding the 46 KB key
    (keylet::pqPublicKeyData). They are created together by bind() when a
    transaction that carries a key is applied, and erased together by
    unbind() for an AccountSet with SetFlag asfRemovePQKey. Nothing else
    writes them.

    A signature check reads the binding record and, through makeSource(),
    looks for the key in this order, stopping at the first that has it:

        1. the memo of verifications already made       (pq::verifyByHash)
        2. the expanded keys in memory                  (pq::verifyByHash)
        3. the node's mapped file of expanded keys      (PQKeyFile)
        4. the key record in the ledger, expanded

    (2) and (3) are the same bytes on a node with a key file: an entry in
    memory is a pointer into the mapping that holds its slot in place.
    Only (4) reads the 46 KB object and expands it, and a ledger object
    that has been read stays in memory, so the point of (3) is that most
    keys never get there. The ledger remains the authority: everything in
    (1) to (3) is addressed by the key's fingerprint, which the binding
    record supplies.

    Every function here is a no-op (or finds nothing) unless
    featurePQSignatures is enabled in the view's rules, so callers in
    consensus code need no extra gating.
*/
namespace pqkey {

/// The binding record of the classical key `id`, if it has a bound key
std::shared_ptr<SLE const>
read(ReadView const& view, AccountID const& id);

/// The fingerprint of the key bound to `id`, if any
std::optional<uint256>
boundHash(ReadView const& view, AccountID const& id);

/** The key bound to `id`, whose fingerprint is `hash`, expanded: from the
    key file if it is there, otherwise read from the ledger, expanded, and
    filed. nullptr if the view has no such key. */
pq::ExpandedKey
loadKey(ReadView const& view, AccountID const& id, uint256 const& hash);

/** A key source for STTx::checkPQSign that answers from `view`.
    The view must outlive the returned object. */
STTx::PQKeySource
makeSource(ReadView const& view);

/** Verify `sig` as a raw post-quantum signature over `msg` with the key
    bound to `id`. std::nullopt if `id` has no bound key. */
std::optional<bool>
verifyBound(
    ReadView const& view,
    AccountID const& id,
    Slice const& msg,
    Slice const& sig);

/** Bytes of post-quantum keys that applying `tx` to `view` would store:
    the keys `tx` carries whose classical keys have no binding in `view`.
    Storing a key costs one drop per byte, on top of the transaction's
    other fees. */
std::uint64_t
unboundKeyBytes(ReadView const& view, STTx const& tx);

/** Create the binding for every key `tx` carries whose classical key has
    none in the view. Called by Transactor after the fee is charged, on the
    tes and the tec path alike: a fee claimed in full buys the binding.

    Only called for transactions whose signatures passed preclaim, which has
    verified that each carried key signed, and that it is the bound key
    where one already exists. The one fee claim that is made without
    preclaim's signature check (tecINSUFF_FEE: the account cannot cover its
    declared fee) binds nothing; see Transactor::reset(). */
TER
bind(ApplyView& view, STTx const& tx, beast::Journal j);

/** Erase the binding of the classical key that single-signed `tx`.
    tecNO_ENTRY if there is none. */
TER
unbind(ApplyView& view, STTx const& tx, beast::Journal j);

//------------------------------------------------------------------------------

/** Set up the node's key caches from its configuration. Called once, when
    the application starts.

        [pq_key_cache]
        path = /var/lib/xahaud/db/pqkeys.cache
        file_mb = 4096
        memory_keys = 128

    path         The mapped file of expanded keys. Default: pqkeys.cache in
                 [database_path]. It is sparse (it takes up disk only for
                 the keys in it), a cache, and safe to delete while the
                 server is stopped. Never truncate it under a running one.
    file_mb      Its size. Each key takes 316 KiB, so 4096 holds about
                 13,200 keys. 0 turns the file off.
    memory_keys  Keys held in place in memory, so that they are never
                 evicted from the file or re-validated. With a file these
                 cost no memory of their own; without one they are 321 KB
                 each on the heap.

    Without the stanza the file is used by a networked server that has a
    [database_path], and not in standalone mode.

    The file is shared by the whole process and is addressed by content, so
    it does not matter which ledger, or which Application, a key came from.
    The first call that opens a file decides which file it is. */
void
configure(BasicConfig const& config, bool standalone, beast::Journal j);

/// The key file, or nullptr if there is none
std::shared_ptr<PQKeyFile>
keyFile();

/// Replace the key file (nullptr: none). For tests.
void
setKeyFile(std::shared_ptr<PQKeyFile> file);

}  // namespace pqkey
}  // namespace ripple

#endif
