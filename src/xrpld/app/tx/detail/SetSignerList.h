//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2014 Ripple Labs Inc.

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

#ifndef RIPPLE_TX_SETSIGNERLIST_H_INCLUDED
#define RIPPLE_TX_SETSIGNERLIST_H_INCLUDED

#include <xrpld/app/ledger/Ledger.h>
#include <xrpld/app/tx/detail/PQKeyLedger.h>
#include <xrpld/app/tx/detail/SignerEntries.h>
#include <xrpld/app/tx/detail/Transactor.h>
#include <xrpl/basics/Log.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <algorithm>
#include <cstdint>
#include <vector>

namespace ripple {

/**
See the README.md for an overview of the SetSignerList transaction that
this class implements.
*/
class SetSignerList : public Transactor
{
private:
    // Values determined during preCompute for use later.
    enum Operation { unknown, set, destroy };
    Operation do_{unknown};
    std::uint32_t quorum_{0};
    std::vector<SignerEntries::SignerEntry> signers_;

public:
    static constexpr ConsequencesFactoryType ConsequencesFactory{Blocker};

    explicit SetSignerList(ApplyContext& ctx) : Transactor(ctx)
    {
    }

    static std::uint32_t
    getFlagsMask(PreflightContext const& ctx);

    static NotTEC
    preflight(PreflightContext const& ctx);

    TER
    doApply() override;
    void
    preCompute() override;

    // Interface used by DeleteAccount
    static TER
    removeFromLedger(
        Application& app,
        ApplyView& view,
        AccountID const& account,
        beast::Journal j);

    static TER
    removeSignersFromLedger(
        Application& app,
        ApplyView& view,
        Keylet const& accountKeylet,
        Keylet const& ownerDirKeylet,
        Keylet const& signerListKeylet,
        beast::Journal j,
        bool releasePQReferences = true);

    static int
    signerCountBasedOwnerCountDelta(std::size_t entryCount, Rules const& rules);

private:
    static void
    writeSignersToSLE(
        ApplyView& view,
        SLE::pointer const& ledgerEntry,
        std::uint32_t flags,
        std::uint32_t quorum,
        std::vector<SignerEntries::SignerEntry> const& signers);

    static std::tuple<
        NotTEC,
        std::uint32_t,
        std::vector<SignerEntries::SignerEntry>,
        Operation>
    determineOperation(STTx const& tx, ApplyFlags flags, beast::Journal j);

    TER
    replaceSignerList();
    TER
    destroySignerList();

    void
    writeSignersToSLE(SLE::pointer const& ledgerEntry, std::uint32_t flags)
        const;

public:
    static NotTEC
    validateQuorumAndSignerEntries(
        std::uint32_t quorum,
        std::vector<SignerEntries::SignerEntry> const& signers,
        AccountID const& account,
        beast::Journal j,
        Rules const&);

    template <typename V>
    static TER
    replaceSignersFromLedger(
        Application& app,
        V& view,
        beast::Journal j,
        AccountID const& acc,
        std::uint32_t quorum,
        std::vector<SignerEntries::SignerEntry> const& signers,
        XRPAmount const mPriorBalance)
    {
        auto const accountKeylet = keylet::account(acc);
        auto const ownerDirKeylet = keylet::ownerDir(acc);
        auto const signerListKeylet = keylet::signers(acc);

        // featurePQSignatures: the signer entries are references to
        // post-quantum key objects. Adjust by the net change, so that
        // replacing a list with one that keeps a signer does not drop (and
        // possibly delete) that signer's key object only to re-reference it.
        std::vector<AccountID> oldSigners;
        if (auto const old = view.read(signerListKeylet))
            for (auto const& e : old->getFieldArray(sfSignerEntries))
                oldSigners.push_back(e.getAccountID(sfAccount));

        // This may be either a create or a replace.  Preemptively remove any
        // old signer list.  May reduce the reserve, so this is done before
        // checking the reserve.
        if (TER const ter = removeSignersFromLedger(
                app,
                view,
                accountKeylet,
                ownerDirKeylet,
                signerListKeylet,
                j,
                /*releasePQReferences=*/false))
            return ter;

        auto const sle = view.peek(accountKeylet);
        if (!sle)
            return tefINTERNAL;

        // Compute new reserve.  Verify the account has funds to meet the
        // reserve.
        std::uint32_t const oldOwnerCount{(*sle)[sfOwnerCount]};

        // The required reserve changes based on featureMultiSignReserve...
        int addedOwnerCount{1};
        std::uint32_t flags{lsfOneOwnerCount};
        if (!view.rules().enabled(featureMultiSignReserve))
        {
            addedOwnerCount =
                signerCountBasedOwnerCountDelta(signers.size(), view.rules());
            flags = 0;
        }

        XRPAmount const newReserve{
            view.fees().accountReserve(oldOwnerCount + addedOwnerCount)};

        // We check the reserve against the starting balance because we want to
        // allow dipping into the reserve to pay fees.  This behavior is
        // consistent with CreateTicket.
        if (mPriorBalance < newReserve)
            return tecINSUFFICIENT_RESERVE;

        // Everything's ducky.  Add the ltSIGNER_LIST to the ledger.
        auto signerList = std::make_shared<SLE>(signerListKeylet);
        view.insert(signerList);
        writeSignersToSLE(view, signerList, flags, quorum, signers);

        // Add the signer list to the account's directory.
        auto const page = view.dirInsert(
            ownerDirKeylet, signerListKeylet, describeOwnerDir(acc));

        JLOG(j.trace()) << "Create signer list for account " << toBase58(acc)
                        << ": " << (page ? "success" : "failure");

        if (!page)
            return tecDIR_FULL;

        signerList->setFieldU64(sfOwnerNode, *page);

        // If we succeeded, the new entry counts against the
        // creator's reserve.
        adjustOwnerCount(view, sle, addedOwnerCount, j);

        std::vector<AccountID> newSigners;
        for (auto const& e : signers)
            newSigners.push_back(e.account);
        pqkey::adjustReferences(
            view, std::move(oldSigners), std::move(newSigners), j);
        return tesSUCCESS;
    }
};

using SignerListSet = SetSignerList;

}  // namespace ripple

#endif
