//------------------------------------------------------------------------------
/*
    This file is part of xahaud: https://github.com/xahau/xahaud
    Copyright (c) 2026, the Xahaud developers.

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

#ifndef XAHAUD_LEDGER_TRACKINGREADVIEW_H_INCLUDED
#define XAHAUD_LEDGER_TRACKINGREADVIEW_H_INCLUDED

#include <xrpld/ledger/ReadView.h>
#include <xrpl/basics/base_uint.h>

#include <optional>
#include <vector>

namespace ripple {

/** ReadView wrapper that records every key and succ() range read against an
    immutable base ReadView during speculative parallel transaction execution.

    Thread safety:
      - Each worker thread owns its own private TrackingReadView instance.
      - The underlying base ReadView must remain immutable for the duration of
        the speculative execution wave.
      - All reads (including negative reads where exists() == false or
        read() == nullptr) and succ() range scans are recorded for exact
        conflict validation during canonical commit.
*/
class TrackingReadView final : public ReadView
{
public:
    struct SuccRange
    {
        key_type start;
        key_type end;
        bool hasResult;  // if true: conflict iff start < w <= end
        bool hasLast;  // if !hasResult && hasLast: conflict iff start < w < end
                       // if !hasResult && !hasLast: conflict iff start < w
    };

    explicit TrackingReadView(ReadView const* base) : base_(base)
    {
        readKeys_.reserve(16);
    }

    TrackingReadView(TrackingReadView const&) = delete;
    TrackingReadView&
    operator=(TrackingReadView const&) = delete;

    std::vector<key_type> const&
    readKeys() const noexcept
    {
        return readKeys_;
    }

    std::vector<SuccRange> const&
    succRanges() const noexcept
    {
        return succRanges_;
    }

    std::vector<key_type> const&
    txReadKeys() const noexcept
    {
        return txReadKeys_;
    }

    bool
    unboundedScan() const noexcept
    {
        return unboundedScan_;
    }

    // ReadView interface

    bool
    open() const override
    {
        return base_->open();
    }

    LedgerInfo const&
    info() const override
    {
        return base_->info();
    }

    Fees const&
    fees() const override
    {
        return base_->fees();
    }

    Rules const&
    rules() const override
    {
        return base_->rules();
    }

    bool
    exists(Keylet const& k) const override
    {
        readKeys_.push_back(k.key);
        return base_->exists(k);
    }

    std::optional<key_type>
    succ(
        key_type const& key,
        std::optional<key_type> const& last = std::nullopt) const override
    {
        auto res = base_->succ(key, last);
        if (res)
        {
            succRanges_.push_back(SuccRange{key, *res, true, false});
        }
        else if (last)
        {
            succRanges_.push_back(SuccRange{key, *last, false, true});
        }
        else
        {
            succRanges_.push_back(SuccRange{key, key_type{}, false, false});
        }
        return res;
    }

    std::shared_ptr<SLE const>
    read(Keylet const& k) const override
    {
        readKeys_.push_back(k.key);
        return base_->read(k);
    }

    std::unique_ptr<sles_type::iter_base>
    slesBegin() const override
    {
        unboundedScan_ = true;
        return base_->slesBegin();
    }

    std::unique_ptr<sles_type::iter_base>
    slesEnd() const override
    {
        return base_->slesEnd();
    }

    std::unique_ptr<sles_type::iter_base>
    slesUpperBound(uint256 const& key) const override
    {
        unboundedScan_ = true;
        return base_->slesUpperBound(key);
    }

    std::unique_ptr<txs_type::iter_base>
    txsBegin() const override
    {
        unboundedScan_ = true;
        return base_->txsBegin();
    }

    std::unique_ptr<txs_type::iter_base>
    txsEnd() const override
    {
        return base_->txsEnd();
    }

    bool
    txExists(key_type const& key) const override
    {
        bool const res = base_->txExists(key);
        if (!res)
            txReadKeys_.push_back(key);
        return res;
    }

    tx_type
    txRead(key_type const& key) const override
    {
        auto res = base_->txRead(key);
        if (!res.first)
            txReadKeys_.push_back(key);
        return res;
    }

private:
    ReadView const* base_;
    mutable std::vector<key_type> readKeys_;
    mutable std::vector<SuccRange> succRanges_;
    mutable std::vector<key_type> txReadKeys_;
    mutable bool unboundedScan_ = false;
};

}  // namespace ripple

#endif
