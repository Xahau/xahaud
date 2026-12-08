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
#include <xrpl/basics/Blob.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>

#include <cstdint>
#include <optional>

namespace ripple {

/** The ltPUBLIC_KEY ledger object (featurePQSignatures): the post-quantum
    key bound to a classical signing key, stored at the keylet of the
    classical key's AccountID.

    Every function here is a no-op (or finds nothing) unless
    featurePQSignatures is enabled in the view's rules, so callers in
    consensus code need no extra gating.

    The object is created by bind() when a transaction that carries a key
    (appended to an sfSigningPubKey) is applied, and erased by unbind() for
    an AccountSet with SetFlag asfRemovePQKey. Nothing else writes it. There is
   no reference count: the binding belongs to the classical key, whichever
   accounts name that key, and lives until that key removes it.
*/
namespace pqkey {

/// The object binding a post-quantum key to the classical key `id`, if any
std::shared_ptr<SLE const>
read(ReadView const& view, AccountID const& id);

/// The key (type | key, as in sfPQPublicKey) bound to `id`, if any
std::optional<Blob>
readKey(ReadView const& view, AccountID const& id);

/** A lookup for STTx::checkPQSign that resolves bound keys against `view`.
    The view must outlive the returned function. */
STTx::PQKeyLookup
makeLookup(ReadView const& view);

/** Bytes of post-quantum keys that applying `tx` to `view` would store:
    the keys `tx` carries whose classical keys have no binding in `view`.
    Storing a key costs one drop per byte, on top of the transaction's
    other fees. */
std::uint64_t
unboundKeyBytes(ReadView const& view, STTx const& tx);

/** Create the binding for every key `tx` carries whose classical key has
    none in the view. Called by Transactor after the fee is charged, on the
    tes and the tec path alike: a claimed fee always buys the binding.

    Only called for transactions whose signatures passed preclaim, which has
    verified that each carried key signed, and that it equals the bound key
    where one already exists. */
TER
bind(ApplyView& view, STTx const& tx, beast::Journal j);

/** Erase the binding of the classical key that single-signed `tx`.
    tecNO_ENTRY if there is none. */
TER
unbind(ApplyView& view, STTx const& tx, beast::Journal j);

}  // namespace pqkey
}  // namespace ripple

#endif
