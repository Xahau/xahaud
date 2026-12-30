//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2026 XRPL-Labs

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

#include <xrpld/app/ledger/Ledger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/HashRouter.h>
#include <xrpld/app/misc/Manifest.h>
#include <xrpld/app/tx/apply.h>
#include <xrpld/app/tx/detail/Export.h>
#include <xrpld/app/tx/detail/Import.h>
#include <xrpld/app/tx/detail/Ingest.h>
#include <xrpld/core/Config.h>
#include <xrpld/shamap/SHAMapInnerNode.h>
#include <xrpl/basics/StringUtilities.h>
#include <xrpl/basics/base64.h>
#include <xrpl/json/json_reader.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/STValidation.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/digest.h>
#include <xrpl/protocol/jss.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <set>

/*  An XPOF is an XPOP's `ledger` and `validation` sections (see Import),
    without `transaction`, plus:

        parent   hex: the parent ledger's header, 118 bytes
        tree     [hex]: every inner node of the transaction tree, as on the
                 wire (SHAMapTreeNode::serializeForWire)
        samples  [{blob, meta}]: the transactions at Ingest::sampleLeaves,
                 in that order, each as its serialized form and metadata

    Canonical form. A free proof must not be a way to store other data, so
    there is one sequence of bytes for what an XPOF proves: Ingest::parse
    rebuilds the document from what it verified and compares it with the
    blob. That is Json::to_string of {ledger, parent, samples, tree,
    validation: {data, unl}} with numbers as numbers (coins a decimal
    string), hex in upper case, base64 padded and unbroken, validations keyed
    by node public key (only ones that count), and tree nodes in ascending
    order of hash in the wire format their branch count calls for. The
    list's version is 1, the form it is given in here (one blob, one
    signature) whatever its publisher serves: nothing reads it, and nothing
    signs it, so any other number would only be a second spelling. No other
    keys, whitespace, repeats or spellings.

    The envelope is as fixed as the blob: see Ingest::make. It repeats two
    things the proof says, the ledger's index and the leaves counted, so
    that both can be compared without parsing the blob (Ingest::preclaim).
*/

namespace ripple {

static std::string
str(Json::Value const& v)
{
    return v.isString() ? v.asString() : std::string{};
}

static std::optional<Blob>
hex(Json::Value const& v)
{
    return v.isString() ? strUnHex(v.asString()) : std::nullopt;
}

std::vector<uint256>
Ingest::sampleLeaves(
    Nodes const& nodes,
    uint256 const& root,
    uint256 const& ledger)
{
    std::vector<uint256> out;
    for (std::uint32_t i = 0; i < samples; ++i)
    {
        auto const target = sha512Half(ledger, i);
        uint256 h = root;
        for (int depth = 0;; ++depth)
        {
            auto const it = nodes.find(h);
            if (it == nodes.end() || !it->second->isInner())
                break;
            if (depth >= 64)
                return {};
            auto const& in = static_cast<SHAMapInnerNode const&>(*it->second);
            int const nibble =
                (target.data()[depth / 2] >> (depth % 2 ? 0 : 4)) & 0xF;
            int b = 0;
            while (b < 16 && in.isEmptyBranch((nibble + b) % 16))
                ++b;
            if (b == 16)
                return {};
            h = in.getChildHash((nibble + b) % 16).as_uint256();
        }
        out.push_back(h);
    }
    return out;
}

// What a sampled transaction paid per signature: its Fee over one more than
// the Signers it carries, never less than the reference fee. Nullopt if the
// Fee is not in drops or the bytes run out.
//
// Read from the serialized form by type code alone, never through this
// build's field table (STObject): a sample is whatever transaction the other
// network's ledger hash picks, of any type and with any field that network
// has, and a proof must verify the same on every build. Parsed as an
// STObject, one with a field this build lacks could not be proven at all,
// and would start to verify on the first release that defined the field, on
// the nodes that had upgraded and no others.
//
// THIS IS CONSENSUS, like ExportSchema's table: the sizes below are the
// other network's serialization as of featureExport, and a type added or
// changed here changes which proofs verify, so it goes behind an amendment.
// Fields are serialized in order of type code, then field code: Fee (6, 8)
// is preceded only by fixed-width types and amounts, so it is always
// reached. Signers (15, 3) lies past blobs and objects; should one of those
// nest a type not sized here, the Signers are not looked for and count as
// none, the same on every node.
static std::optional<std::uint64_t>
sampleUnit(Slice tx)
{
    constexpr std::uint64_t notNative = 0xA000'0000'0000'0000ull;  // IOU, MPT
    constexpr std::uint64_t positive = 0x4000'0000'0000'0000ull;
    try
    {
        SerialIter sit(tx);
        // pass over one value of type `type`; false if its size is not known
        auto const skip = [&](int type, int depth, auto const& self) -> bool {
            switch (type)
            {
                    // clang-format off
                case 16: sit.skip(1); return true;   // UINT8
                case 1:  sit.skip(2); return true;   // UINT16
                case 2:  case 10: sit.skip(4); return true;   // UINT32, INT32
                case 3:  case 11: sit.skip(8); return true;   // UINT64, INT64
                case 9:  case 20: sit.skip(12); return true;  // NUMBER, UINT96
                case 4:  sit.skip(16); return true;  // UINT128
                case 17: case 26: sit.skip(20); return true;  // UINT160, CURRENCY
                case 21: sit.skip(24); return true;  // UINT192
                case 5:  sit.skip(32); return true;  // UINT256
                case 22: sit.skip(48); return true;  // UINT384
                case 23: sit.skip(64); return true;  // UINT512
                // clang-format on
                case 6: {  // AMOUNT: 8 bytes of drops, 48 of an IOU, 33 of MPT
                    auto const v = sit.get64();
                    if (v & 0x8000'0000'0000'0000ull)
                        sit.skip(40);
                    else if (v & 0x2000'0000'0000'0000ull)
                        sit.skip(25);
                    return true;
                }
                case 7:   // VL
                case 8:   // ACCOUNT
                case 19:  // VECTOR256
                    sit.skip(sit.getVLDataLength());
                    return true;
                case 14:  // OBJECT, to its end marker (14, 1)
                case 15:  // ARRAY, to its end marker (15, 1)
                    if (depth >= 10)
                        return false;
                    for (;;)
                    {
                        int t, f;
                        sit.getFieldID(t, f);
                        if (t == type && f == 1)
                            return true;
                        if (!self(t, depth + 1, self))
                            return false;
                    }
                default:  // PATHSET, ISSUE, XCHAIN_BRIDGE, or one not known
                    return false;
            }
        };

        std::uint64_t fee = 0, signers = 0;
        while (!sit.empty())
        {
            int type, field;
            sit.getFieldID(type, field);
            if (type == 6 && field == 8)  // Fee
            {
                auto const v = sit.get64();
                if (v & notNative)
                    return std::nullopt;
                fee = (v & positive) ? (v & ~positive) : 0;
            }
            else if (type == 15 && field == 3)  // Signers
            {
                for (std::uint64_t n = 0;; ++n)
                {
                    int t, f;
                    sit.getFieldID(t, f);
                    if (t == 15 && f == 1)
                    {
                        signers = n;
                        break;
                    }
                    if (t != 14 || !skip(14, 1, skip))
                        break;
                }
                break;
            }
            else if (
                type > 15 || (type == 15 && field > 3) || !skip(type, 0, skip))
                break;
        }
        return std::max<std::uint64_t>(
            Export::xrplBaseFee.drops(), fee / (1 + signers));
    }
    catch (std::exception const&)
    {
        return std::nullopt;
    }
}

std::uint32_t
Ingest::fold(std::uint32_t unit, std::uint32_t sample)
{
    return std::max<std::uint64_t>(
        Export::xrplBaseFee.drops(), (7ull * unit + sample) / 8);
}

std::optional<Ingest::Xpof>
Ingest::parse(Slice blob, beast::Journal j)
{
    auto const fail = [&](std::string const& why) {
        JLOG(j.warn()) << "Ingest: " << why;
        return std::optional<Xpof>{};
    };
    try
    {
        Json::Value x;
        if (!Json::Reader().parse(
                std::string(
                    reinterpret_cast<char const*>(blob.data()), blob.size()),
                x) ||
            !x.isObject())
            return fail("not JSON");

        // Json::Value::operator[] on anything but an object (or null) is
        // undefined behaviour, not an exception the catch below would see,
        // and this runs in preflight on whatever blob a transaction brings:
        // so the shape is checked before anything is read through it.
        if (!x[jss::ledger].isObject() || !x[jss::validation].isObject() ||
            !x[jss::validation][jss::unl].isObject() || !x["tree"].isArray() ||
            !x["samples"].isArray())
            return fail("not an XPOF");

        // the ledger, hashed from its header fields as an XPOP gives them
        LedgerInfo info;
        auto const& lg = x[jss::ledger];
        auto const coins = to_uint64(str(lg[jss::coins]));
        if (!coins || !info.parentHash.parseHex(str(lg[jss::phash])) ||
            !info.txHash.parseHex(str(lg[jss::txroot])) ||
            !info.accountHash.parseHex(str(lg[jss::acroot])))
            return fail("bad ledger header");
        info.seq = lg[jss::index].asUInt();
        info.drops = XRPAmount{static_cast<std::int64_t>(*coins)};
        info.parentCloseTime =
            NetClock::time_point{NetClock::duration{lg[jss::pclose].asUInt()}};
        info.closeTime =
            NetClock::time_point{NetClock::duration{lg[jss::close].asUInt()}};
        info.closeTimeResolution = NetClock::duration{lg[jss::cres].asUInt()};
        info.closeFlags = lg[jss::flags].asUInt();
        // the header hashes these two as single bytes, so a larger number
        // would be a second way of writing the same ledger
        if (lg[jss::cres].asUInt() > 0xFF || lg[jss::flags].asUInt() > 0xFF)
            return fail("bad ledger header");
        info.hash = calculateLedgerHash(info);

        // its parent, bound by phash: what was burned between them is what
        // this ledger's transactions paid
        auto const parent = hex(x["parent"]);
        if (!parent || parent->size() != 118)
            return fail("bad parent header");
        auto const p = deserializeHeader(makeSlice(*parent));
        if (calculateLedgerHash(p) != info.parentHash ||
            p.seq + 1 != info.seq || p.drops < info.drops)
            return fail("parent header does not match");
        std::uint64_t const burn = (p.drops - info.drops).drops();

        // the UNL: a validator list signed by its publisher, whose signing
        // keys the validations below must come from
        auto const& unl = x[jss::validation][jss::unl];
        auto const m =
            deserializeManifest(base64_decode(str(unl[jss::manifest])));
        auto const data = base64_decode(str(unl[jss::blob]));
        auto const sig = hex(unl[jss::signature]);
        Json::Value list;
        if (!m || !m->signingKey || !m->verify() || !sig ||
            !verify(*m->signingKey, makeSlice(data), makeSlice(*sig)) ||
            !Json::Reader().parse(data, list) || !list.isObject() ||
            !list[jss::validators].isArray())
            return fail("bad UNL");
        std::set<PublicKey> keys;
        for (auto const& v : list[jss::validators])
        {
            // the list is only known to be its publisher's own here (who
            // that is, preclaim checks), so its entries are untrusted too
            if (!v.isObject())
                return fail("bad UNL");
            if (auto const vm =
                    deserializeManifest(base64_decode(str(v[jss::manifest])));
                vm && vm->signingKey && vm->verify())
                keys.insert(*vm->signingKey);
        }
        // four fifths of the entries, rounded up, as Import counts an
        // XPOP's: rounded down, 4 of 6 or 27 of 34 would pass for a quorum
        auto const quorum = std::max<std::size_t>(
            1, (list[jss::validators].size() * 4 + 4) / 5);

        // the validations: every one given must count (canonical form),
        // so none that fails to parse or verify, is for another ledger or
        // is from a key off the list is passed over, as an XPOP's are
        std::set<PublicKey> agreed;
        Json::Value canonData{Json::objectValue};
        for (auto const& v : x[jss::validation][jss::data])
        {
            auto const raw = hex(v);
            if (!raw)
                return fail("bad validation");
            SerialIter sit(makeSlice(*raw));
            STValidation const val(
                sit, [](PublicKey const& pk) { return calcNodeID(pk); }, false);
            if (val.getLedgerHash() != info.hash ||
                !keys.count(val.getSignerPublic()) || !val.isValid() ||
                !agreed.insert(val.getSignerPublic()).second)
                return fail("validation does not count");
            canonData[toBase58(TokenType::NodePublic, val.getSignerPublic())] =
                strHex(*raw);
        }
        if (agreed.size() < quorum)
            return fail("below quorum");

        // the tree: inner nodes only, all of them hanging off txroot, each
        // once; whatever hangs off one and is not among them is a leaf
        Nodes nodes;
        for (auto const& n : x["tree"])
        {
            auto const raw = hex(n);
            auto const node =
                raw ? SHAMapTreeNode::makeFromWire(makeSlice(*raw)) : nullptr;
            if (!node || !node->isInner())
                return fail("bad tree node");
            if (!nodes.emplace(node->getHash().as_uint256(), node).second)
                return fail("tree node given twice");
        }
        std::set<uint256> reached;
        std::uint32_t leaves = 0;
        auto const walk =
            [&](uint256 const& h, int depth, auto const& walk) -> bool {
            auto const it = nodes.find(h);
            if (it == nodes.end())
            {
                ++leaves;
                return true;
            }
            if (depth > 64 || !reached.insert(h).second)
                return false;
            auto const& in = static_cast<SHAMapInnerNode const&>(*it->second);
            for (int b = 0; b < 16; ++b)
                if (!in.isEmptyBranch(b) &&
                    !walk(in.getChildHash(b).as_uint256(), depth + 1, walk))
                    return false;
            return true;
        };
        if (!nodes.count(info.txHash) || !walk(info.txHash, 0, walk) ||
            reached.size() != nodes.size())
            return fail("tree does not hang off txroot");

        // the samples: the leaves the ledger's hash picks, in full, so the
        // fee comes from a median no one party can choose or own
        auto const want = sampleLeaves(nodes, info.txHash, info.hash);
        auto const& given = x["samples"];
        if (want.empty() || !given.isArray() || given.size() != want.size())
            return fail("samples missing");
        std::vector<std::uint64_t> units;
        Json::Value canonSamples{Json::arrayValue};
        for (Json::UInt i = 0; i < want.size(); ++i)
        {
            if (!given[i].isObject())
                return fail("bad sample");
            auto const tx = hex(given[i][jss::blob]);
            auto const meta = hex(given[i][jss::meta]);
            if (!tx || !meta)
                return fail("bad sample");
            auto& cs = canonSamples.append(Json::objectValue);
            cs[jss::blob] = strHex(*tx);
            cs[jss::meta] = strHex(*meta);
            Serializer s;
            s.addVL(*tx);
            s.addVL(*meta);
            s.addBitString(
                sha512Half(HashPrefix::transactionID, makeSlice(*tx)));
            if (sha512Half(HashPrefix::txNode, s.slice()) != want[i])
                return fail("sample is not the leaf");
            // by its bytes, not this build's fields: a type or field this
            // network lacks is still a fee (sampleUnit)
            auto const unit = sampleUnit(makeSlice(*tx));
            if (!unit)
                return fail("bad sample");
            units.push_back(*unit);
        }
        std::sort(units.begin(), units.end());

        // The canonical form (see the top of this file): the document as
        // rebuilt from what was verified above must be the blob itself.
        {
            Json::Value c{Json::objectValue};
            auto& cl = c[jss::ledger] = Json::objectValue;
            cl[jss::index] = info.seq;
            cl[jss::coins] = std::to_string(info.drops.drops());
            cl[jss::phash] = to_string(info.parentHash);
            cl[jss::txroot] = to_string(info.txHash);
            cl[jss::acroot] = to_string(info.accountHash);
            cl[jss::pclose] = info.parentCloseTime.time_since_epoch().count();
            cl[jss::close] = info.closeTime.time_since_epoch().count();
            cl[jss::cres] = info.closeTimeResolution.count();
            cl[jss::flags] = info.closeFlags;
            c["parent"] = strHex(*parent);
            auto& cv = c[jss::validation] = Json::objectValue;
            cv[jss::data] = std::move(canonData);
            auto& cu = cv[jss::unl] = Json::objectValue;
            cu[jss::public_key] = strHex(m->masterKey);
            cu[jss::manifest] =
                base64_encode(base64_decode(str(unl[jss::manifest])));
            cu[jss::blob] = base64_encode(data);
            cu[jss::signature] = strHex(*sig);
            cu[jss::version] = 1;
            auto& ct = c["tree"] = Json::arrayValue;
            for (auto const& [hash, node] : nodes)
            {
                Serializer s;
                node->serializeForWire(s);
                ct.append(strHex(s.slice()));
            }
            c["samples"] = std::move(canonSamples);
            auto const canonical = to_string(c);
            if (canonical.size() != blob.size() ||
                std::memcmp(canonical.data(), blob.data(), blob.size()) != 0)
                return fail("not in canonical form");
        }

        return Xpof{
            info,
            burn,
            leaves,
            static_cast<std::uint32_t>(std::min<std::uint64_t>(
                units[units.size() / 2],
                std::numeric_limits<std::uint32_t>::max())),
            m->masterKey,
            list[jss::sequence].asUInt(),
            list[jss::effective].asUInt(),
            list[jss::expiration].asUInt()};
    }
    catch (std::exception const& e)
    {
        return fail(e.what());
    }
}

STTx
Ingest::make(
    std::uint32_t networkID,
    std::uint32_t remote,
    std::uint32_t seq,
    std::uint32_t leaves,
    Slice blob)
{
    return STTx(ttINGEST, [&](STObject& o) {
        o[sfAccount] = AccountID{};
        o[sfSequence] = 0;
        o[sfFee] = XRPAmount{0};
        o[sfSigningPubKey] = Slice{};
        // as preflight0 has it: required above 1024, refused at or below
        if (networkID > 1024)
            o[sfNetworkID] = networkID;
        o[sfRemoteNetworkID] = remote;
        o[sfLedgerSequence] = seq;
        o[sfTransactionCount] = leaves;
        o[sfBlob] = blob;
    });
}

bool
Ingest::isCanonical(STTx const& tx, std::uint32_t networkID) noexcept
{
    try
    {
        if (tx.getTxnType() != ttINGEST)
            return false;
        auto const blob = tx.getFieldVL(sfBlob);
        auto const actual = tx.getSerializer();
        auto const canonical = make(
                                   networkID,
                                   tx[sfRemoteNetworkID],
                                   tx[sfLedgerSequence],
                                   tx[sfTransactionCount],
                                   makeSlice(blob))
                                   .getSerializer();
        return actual.slice() == canonical.slice();
    }
    catch (std::exception const&)
    {
        return false;
    }
}

std::optional<Ingest::Xpof>
Ingest::proof(STTx const& tx, std::uint32_t networkID, beast::Journal j)
{
    if (!isCanonical(tx, networkID))
    {
        JLOG(j.warn()) << "Ingest: not the canonical envelope";
        return std::nullopt;
    }
    auto const blob = tx.getFieldVL(sfBlob);
    if (blob.size() > maxBlob)
        return std::nullopt;
    auto x = parse(makeSlice(blob), j);
    if (!x || x->ledger.seq != tx[sfLedgerSequence] ||
        x->leaves != tx[sfTransactionCount])
        return std::nullopt;
    return x;
}

XRPAmount
Ingest::calculateBaseFee(ReadView const&, STTx const&)
{
    // nobody's transaction, so nobody's to pay for (see Ingest.h)
    return XRPAmount{0};
}

// A ttINGEST has no account and no signature (see Ingest.h), so like Change
// and Cron it takes preflight0 in place of preflight1, which requires an
// account, and of preflight2, which requires its signature: what stands in
// for both is Ingest::preflight, the one envelope and the proof inside it.
template <>
NotTEC
Transactor::invokePreflight<Ingest>(PreflightContext const& ctx)
{
    if (!ctx.rules.enabled(featureExport))
        return temDISABLED;

    // 0 means "Allow any flags": the canonical envelope has no Flags at all
    if (auto const ret = preflight0(ctx, 0))
        return ret;

    return Ingest::preflight(ctx);
}

NotTEC
Ingest::preflight(PreflightContext const& ctx)
{
    // The proof is checked where any other transaction's signature is, and
    // remembered there by id (checkValidity): once for a transaction,
    // however often it is offered or applied. Anything but the one envelope
    // has no proof to stand in for a signature, whatever it is signed with.
    if (!isCanonical(ctx.tx, ctx.app.config().NETWORK_ID) ||
        checkValidity(
            ctx.app.getHashRouter(), ctx.tx, ctx.rules, ctx.app.config())
                .first == Validity::SigBad)
        return temMALFORMED;
    return tesSUCCESS;
}

TER
Ingest::preclaim(PreclaimContext const& ctx)
{
    // Whether the record has room for this proof is decided first and from
    // the envelope alone, which says what the proof says of its ledger and
    // its leaves (proof): most that are refused are refused here, and none
    // of those is parsed for it.
    auto const seq = ctx.tx[sfLedgerSequence];
    auto const nid = ctx.tx[sfRemoteNetworkID];
    std::uint64_t const now =
        ctx.view.parentCloseTime().time_since_epoch().count();
    if (auto const sle = ctx.view.read(keylet::exportFee(nid)))
    {
        std::uint64_t const last = (*sle)[sfParentCloseTime];
        if (last != now)
        {
            // one sample a minute, and only ever of a newer ledger
            if (now < last + spacing)
                return tefALREADY;
            if (seq <= (*sle)[sfLedgerSequence])
                return tefPAST_SEQ;
        }
        else
        {
            // Recorded in this very ledger: only a proof that counts at
            // least twice the leaves takes its place, and never to move the
            // record back. Twice, not merely more: a proof is free and up
            // to maxBlob long, and each that is taken stays in the open
            // ledger and is relayed, so a chain of proofs each one leaf
            // fuller than the last would be as long as the ledger there is
            // large. Doubling bounds it by the logarithm of that. (A closed
            // ledger applies the fullest first, so there this only ever
            // refuses.)
            std::uint64_t const have = (*sle)[sfTransactionCount];
            std::uint64_t const count = ctx.tx[sfTransactionCount];
            if (count <= have || count < 2 * have ||
                seq < (*sle)[sfLedgerSequence])
                return tefALREADY;
        }
    }

    auto const x = parse(makeSlice(ctx.tx.getFieldVL(sfBlob)), ctx.j);
    if (!x)
        return tefINTERNAL;

    // The UNL's publisher must be one Import trusts for this very network,
    // its list in date and no older than one already used. A list not yet
    // effective, or expired, is no fault in the transaction: a tef, so the
    // proof is not remembered as malformed by a node that saw it too early.
    if (x->vlEffective > now || x->vlExpiration <= now)
        return tefFAILURE;
    if (auto const vl = ctx.view.read(keylet::import_vlseq(x->vlKey));
        vl && (*vl)[sfImportSequence] > x->vlSeq)
        return tefPAST_IMPORT_VL_SEQ;
    // The ledger only: every node applies an Ingest, so what a node's own
    // config says must not decide it.
    if (Import::vlNetwork(ctx.view, x->vlKey) != nid)
        return telIMPORT_VL_KEY_NOT_RECOGNISED;
    return tesSUCCESS;
}

TER
Ingest::doApply()
{
    auto const x = parse(makeSlice(ctx_.tx.getFieldVL(sfBlob)), j_);
    if (!x)
        return tefINTERNAL;

    auto& view = ctx_.view();
    auto const nid = ctx_.tx[sfRemoteNetworkID];
    auto sle = view.peek(keylet::exportFee(nid));
    bool const created = !sle;
    if (created)
    {
        sle = std::make_shared<SLE>(keylet::exportFee(nid));
        (*sle)[sfRemoteNetworkID] = nid;
    }

    // A newer sample (preclaim takes no other) folds the one recorded into
    // the unit first, so the unit trails the record by one sample. A fuller
    // proof taking the place of one recorded in this same ledger folds
    // nothing: the sample it replaces never stood.
    std::uint32_t const now = view.parentCloseTime().time_since_epoch().count();
    if (created)
        (*sle)[sfExportFeeUnit] = x->median;
    else if ((*sle)[sfParentCloseTime] != now)
        (*sle)[sfExportFeeUnit] =
            fold((*sle)[sfExportFeeUnit], (*sle)[sfSampleFee]);
    (*sle)[sfLedgerSequence] = x->ledger.seq;
    (*sle)[sfTransactionCount] = x->leaves;
    (*sle)[sfBurnedDrops] = x->burn;
    (*sle)[sfSampleFee] = x->median;
    (*sle)[sfParentCloseTime] = now;
    if (created)
        view.insert(sle);
    else
        view.update(sle);
    return tesSUCCESS;
}

}  // namespace ripple
