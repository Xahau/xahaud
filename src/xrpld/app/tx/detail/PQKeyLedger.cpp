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

#include <xrpld/app/misc/PQKeyFile.h>
#include <xrpld/app/tx/detail/PQKeyLedger.h>
#include <xrpl/basics/Log.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/PQPublicKey.h>
#include <xrpl/protocol/PublicKey.h>

#include <algorithm>
#include <mutex>

namespace ripple {
namespace pqkey {

namespace {

std::mutex keyFileMutex;
std::shared_ptr<PQKeyFile> theKeyFile;

std::uint32_t
entryBytes()
{
    return static_cast<std::uint32_t>(pq::expandedKeyBytes(pq::KeyType::uovIp));
}

// The key file, if there is one and it holds entries of the right size.
std::shared_ptr<PQKeyFile>
usableFile()
{
    std::lock_guard lock(keyFileMutex);
    if (theKeyFile && theKeyFile->entryBytes() == entryBytes())
        return theKeyFile;
    return nullptr;
}

}  // namespace

std::shared_ptr<PQKeyFile>
keyFile()
{
    std::lock_guard lock(keyFileMutex);
    return theKeyFile;
}

void
setKeyFile(std::shared_ptr<PQKeyFile> file)
{
    std::lock_guard lock(keyFileMutex);
    theKeyFile = std::move(file);
}

void
configure(BasicConfig const& config, bool standalone, beast::Journal j)
{
    static constexpr char sectionName[] = "pq_key_cache";
    bool const hasSection = config.exists(sectionName);
    Section const& section = config.section(sectionName);

    std::size_t memoryKeys = 128;
    set(memoryKeys, "memory_keys", section);
    pq::setExpandedCacheEntries(memoryKeys);

    std::uint64_t fileMb = 4096;
    set(fileMb, "file_mb", section);

    std::string path;
    set(path, "path", section);
    if (path.empty())
    {
        // By default only a networked server with a database directory
        // keeps a key file. Naming a path asks for one anywhere.
        std::string const dbPath = config.legacy("database_path");
        if ((standalone && !hasSection) || dbPath.empty())
            return;
        path = dbPath + "/pqkeys.cache";
    }

    if (fileMb == 0)
        return;

    std::lock_guard lock(keyFileMutex);
    if (theKeyFile && theKeyFile->isOpen())
        // One file for the process. It is addressed by content, so a
        // second Application loses nothing by sharing the first one's.
        return;

    // At least a handful of slots; at most what a 32-bit slot number and
    // any plausible disk allow.
    std::uint64_t const slots = std::clamp<std::uint64_t>(
        fileMb * 1024 * 1024 / PQKeyFile::slotStride(entryBytes()),
        16,
        16 * 1024 * 1024);

    auto file = PQKeyFile::open(
        path, static_cast<std::uint32_t>(slots), entryBytes(), j);
    if (file->isOpen())
        theKeyFile = std::move(file);
}

//------------------------------------------------------------------------------

std::shared_ptr<SLE const>
read(ReadView const& view, AccountID const& id)
{
    if (!view.rules().enabled(featurePQSignatures))
        return nullptr;
    return view.read(keylet::pqPublicKey(id));
}

std::optional<uint256>
boundHash(ReadView const& view, AccountID const& id)
{
    auto const sle = read(view, id);
    if (!sle || !sle->isFieldPresent(sfPQKeyHash))
        return std::nullopt;
    return sle->getFieldH256(sfPQKeyHash);
}

pq::ExpandedKey
loadKey(ReadView const& view, AccountID const& id, uint256 const& hash)
{
    if (!view.rules().enabled(featurePQSignatures))
        return nullptr;

    auto const file = usableFile();

    // In the file: a pointer into the mapping. Nothing is read from the
    // ledger, copied, or expanded.
    if (file)
        if (auto key = file->get(hash))
            return key;

    // Not in the file: the ledger. This is the read that brings the 46 KB
    // object into memory, where it stays.
    auto const sle = view.read(keylet::pqPublicKeyData(id));
    if (!sle || !sle->isFieldPresent(sfPQPublicKey))
        return nullptr;

    Blob const key = sle->getFieldVL(sfPQPublicKey);

    // The two records are written together and the invariant checks that
    // they agree. Should they ever not, every node must still give the same
    // answer, and "no usable key" is the one they can all reach.
    if (pq::keyHash(makeSlice(key)) != hash)
        return nullptr;

    auto expanded = pq::expand(makeSlice(key));
    if (!expanded)
        return nullptr;

    // File it, and use the file's copy if there is one: then this key costs
    // no heap, and the page cache decides whether it stays in memory.
    if (file)
        if (auto filed = file->put(hash, expanded.get()))
            return filed;
    return expanded;
}

// A verification against the key with this fingerprint has failed, having
// used `key`. If those bytes are the file's, are they what was stored?
//
// It is the bytes that were used that are asked about, not the entry the
// file has under the fingerprint now. Keys are shared between threads (the
// one that builds a ledger and the ones that check transactions as they
// arrive): when one of them finds a damaged entry it discards it and files
// a sound copy, and another that was verifying with the damaged bytes at
// that moment would be told all is well, and take its failure as final. In
// preclaim that is a tef on this node alone.
static bool
keyIntact(uint256 const& hash, pq::ExpandedKey const& key)
{
    auto const file = usableFile();
    return !file || file->intact(hash, key.get());
}

STTx::PQKeySource
makeSource(ReadView const& view)
{
    STTx::PQKeySource source;
    source.bound = [&view](AccountID const& id) { return boundHash(view, id); };
    source.load = [&view](AccountID const& id, uint256 const& hash) {
        return loadKey(view, id, hash);
    };
    source.intact = [](AccountID const&,
                       uint256 const& hash,
                       pq::ExpandedKey const& key) {
        return keyIntact(hash, key);
    };
    return source;
}

std::optional<bool>
verifyBound(
    ReadView const& view,
    AccountID const& id,
    Slice const& msg,
    Slice const& sig)
{
    auto const hash = boundHash(view, id);
    if (!hash)
        return std::nullopt;
    return pq::verifyByHash(
               *hash,
               msg,
               sig,
               [&] { return loadKey(view, id, *hash); },
               [&](pq::ExpandedKey const& key) {
                   return keyIntact(*hash, key);
               }) == pq::Verdict::good;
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
        auto const binding = keylet::pqPublicKey(id);
        if (view.exists(binding))
            continue;

        if (!pq::isPublicKey(makeSlice(key)))
            return tefINTERNAL;  // LCOV_EXCL_LINE: inlinePQKeys() filtered

        auto const data = keylet::pqPublicKeyData(id);
        if (view.exists(data))
            return tefINTERNAL;  // LCOV_EXCL_LINE: the two exist together

        uint256 const hash = pq::keyHash(makeSlice(key));

        auto sleBinding = std::make_shared<SLE>(binding);
        sleBinding->setAccountID(sfAccount, id);
        sleBinding->setFieldH256(sfPQKeyHash, hash);
        view.insert(sleBinding);

        auto sleData = std::make_shared<SLE>(data);
        sleData->setAccountID(sfAccount, id);
        sleData->setFieldVL(sfPQPublicKey, key);
        view.insert(sleData);

        // A key that has just been bound is about to be used. File its
        // expanded form, which checking this transaction has normally left
        // in memory, so that later checks find it without reading the
        // ledger object. Only for a closing ledger: an open ledger is a
        // guess at what will be applied.
        if (!view.open())
            if (auto const file = usableFile())
            {
                auto expanded = pq::findExpanded(hash);
                if (!expanded)
                    expanded = pq::expand(makeSlice(key));
                if (expanded)
                    file->put(hash, expanded.get());
            }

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
    auto const sleBinding = view.peek(keylet::pqPublicKey(id));
    if (!sleBinding)
        return tecNO_ENTRY;

    view.erase(sleBinding);
    if (auto const sleData = view.peek(keylet::pqPublicKeyData(id)))
        view.erase(sleData);

    JLOG(j.trace()) << "Post-quantum key removed from " << toBase58(id);
    return tesSUCCESS;
}

}  // namespace pqkey
}  // namespace ripple
