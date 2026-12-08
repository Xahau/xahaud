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

#include <xrpld/app/tx/detail/PQKeyLedger.h>
#include <xrpl/basics/Log.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/PQPublicKey.h>
#include <xrpl/protocol/PublicKey.h>

namespace ripple {
namespace pqkey {

std::shared_ptr<SLE const>
read(ReadView const& view, AccountID const& id)
{
    if (!view.rules().enabled(featurePQSignatures))
        return nullptr;
    return view.read(keylet::pqPublicKey(id));
}

std::optional<Blob>
readKey(ReadView const& view, AccountID const& id)
{
    auto const sle = read(view, id);
    if (!sle)
        return std::nullopt;
    return sle->getFieldVL(sfPQPublicKey);
}

STTx::PQKeyLookup
makeLookup(ReadView const& view)
{
    return [&view](AccountID const& id) { return readKey(view, id); };
}

std::uint64_t
unboundKeyBytes(ReadView const& view, STTx const& tx)
{
    if (!view.rules().enabled(featurePQSignatures))
        return 0;
    std::uint64_t bytes = 0;
    for (auto const& [id, key] : tx.inlinePQKeys())
        if (!view.exists(keylet::pqPublicKey(id)))
            bytes += key.size();
    return bytes;
}

TER
bind(ApplyView& view, STTx const& tx, beast::Journal j)
{
    if (!view.rules().enabled(featurePQSignatures))
        return tesSUCCESS;

    for (auto const& [id, key] : tx.inlinePQKeys())
    {
        auto const k = keylet::pqPublicKey(id);
        if (view.exists(k))
            continue;

        if (!pq::isPublicKey(makeSlice(key)))
            return tefINTERNAL;  // LCOV_EXCL_LINE: inlinePQKeys() filtered

        auto sle = std::make_shared<SLE>(k);
        sle->setAccountID(sfAccount, id);
        sle->setFieldVL(sfPQPublicKey, key);
        view.insert(sle);

        JLOG(j.trace()) << "Post-quantum key bound to " << toBase58(id);
    }
    return tesSUCCESS;
}

TER
unbind(ApplyView& view, STTx const& tx, beast::Journal j)
{
    if (!view.rules().enabled(featurePQSignatures))
        return tesSUCCESS;

    auto const signingPubKey = tx.getSigningPubKey();
    Slice const spk = pq::classicalSigningKey(true, makeSlice(signingPubKey));
    if (!publicKeyType(spk))
        // No signing key: a simulation. There is nothing to act on.
        return tecNO_ENTRY;

    auto const id = calcAccountID(PublicKey(spk));
    auto const sle = view.peek(keylet::pqPublicKey(id));
    if (!sle)
        return tecNO_ENTRY;

    view.erase(sle);
    JLOG(j.trace()) << "Post-quantum key removed from " << toBase58(id);
    return tesSUCCESS;
}

}  // namespace pqkey
}  // namespace ripple
