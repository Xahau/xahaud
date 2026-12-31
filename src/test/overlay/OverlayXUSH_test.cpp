//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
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

#include <test/jtx.h>

#include <xrpld/app/misc/HashRouter.h>
#include <xrpld/core/JobQueue.h>
#include <xrpld/overlay/detail/OverlayImpl.h>
#include <xrpld/overlay/detail/XUSH.h>

#include <xrpl/beast/net/IPAddressConversion.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/resource/ResourceManager.h>

#include <boost/asio/ip/udp.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace ripple {
namespace test {

// Tests the UDP Superhighway (XUSH) handling in OverlayImpl: inbound datagram
// processing, outbound publishing and the XUSHPEER advertisement timer.
class OverlayXUSH_test : public beast::unit_test::suite
{
    using udp = boost::asio::ip::udp;

    static std::unique_ptr<Config>
    highway(std::unique_ptr<Config> cfg)
    {
        cfg->UDP_HIGHWAY = true;
        return cfg;
    }

    static beast::IP::Endpoint
    ep(std::string const& s)
    {
        return beast::IP::Endpoint::from_string(s);
    }

    static std::set<beast::IP::Endpoint>
    asSet(std::vector<beast::IP::Endpoint> const& v)
    {
        return {v.begin(), v.end()};
    }

    static Slice
    slice(Buffer const& b)
    {
        return Slice(b.data(), b.size());
    }

    static std::string
    str(Buffer const& b)
    {
        return std::string(reinterpret_cast<char const*>(b.data()), b.size());
    }

    static Buffer
    serialize(STTx const& stx)
    {
        Serializer s;
        stx.add(s);
        return Buffer(s.data(), s.size());
    }

    // A pseudo-transaction, which servers never submit
    static STTx
    pseudoTx()
    {
        return STTx(ttAMENDMENT, [](auto& obj) {
            obj.setAccountID(sfAccount, AccountID());
            obj.setFieldH256(sfAmendment, uint256(2));
            obj.setFieldU32(sfLedgerSequence, 5);
        });
    }

    // A local UDP socket that highway datagrams can be sent to
    struct Sink
    {
        boost::asio::io_context io;
        udp::socket socket;

        explicit Sink(boost::asio::ip::address const& addr)
            : socket(io, udp::endpoint(addr, 0))
        {
            socket.non_blocking(true);
        }

        beast::IP::Endpoint
        endpoint() const
        {
            auto const local = socket.local_endpoint();
            return beast::IP::Endpoint(local.address(), local.port());
        }

        void
        sendTo(Buffer const& datagram, std::uint16_t port)
        {
            socket.send_to(
                boost::asio::buffer(datagram.data(), datagram.size()),
                udp::endpoint(socket.local_endpoint().address(), port));
        }

        std::optional<std::string>
        receive(std::chrono::milliseconds timeout = std::chrono::seconds(5))
        {
            auto const deadline = std::chrono::steady_clock::now() + timeout;
            std::array<char, 4096> buf;
            while (std::chrono::steady_clock::now() < deadline)
            {
                udp::endpoint from;
                boost::system::error_code ec;
                auto const n =
                    socket.receive_from(boost::asio::buffer(buf), from, 0, ec);
                if (!ec)
                    return std::string(buf.data(), n);
                if (ec != boost::asio::error::would_block &&
                    ec != boost::asio::error::try_again)
                    return std::nullopt;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return std::nullopt;
        }

        // Receives datagrams until one of the given type arrives
        std::optional<std::string>
        receive(xush::MessageType type)
        {
            while (auto d = receive())
            {
                if (xush::classify(makeSlice(*d)) == type)
                    return d;
            }
            return std::nullopt;
        }
    };

    struct Fixture
    {
        jtx::Env env;
        OverlayImpl& overlay;
        PeerFinder::Manager& peerFinder;
        Resource::Manager& resources;

        Fixture(
            beast::unit_test::suite& suite,
            bool enabled,
            FeatureBitset features = jtx::testable_amendments())
            : env(suite,
                  enabled ? jtx::envconfig(highway) : jtx::envconfig(),
                  features)
            , overlay(dynamic_cast<OverlayImpl&>(env.app().overlay()))
            , peerFinder(overlay.peerFinder())
            , resources(env.app().getResourceManager())
        {
        }

        // Delivers a datagram as if it had been received from `remote`
        void
        deliver(Buffer const& datagram, beast::IP::Endpoint const& remote)
        {
            overlay.processXUSH(
                str(datagram), beast::IP::to_asio_endpoint(remote));
        }

        void
        deliver(
            std::vector<Buffer> const& datagrams,
            beast::IP::Endpoint const& remote)
        {
            for (auto const& d : datagrams)
                deliver(d, remote);
        }

        // The penalties the highway has taken from `remote`'s address, in its
        // own table (never in the resource manager)
        std::uint64_t
        penalties(beast::IP::Endpoint const& remote)
        {
            env.app().getJobQueue().rendezvous();
            return overlay.xushSources().penalties(remote.address());
        }

        // Whether the resource manager has charged `remote`'s address
        bool
        resourceCharged(beast::IP::Endpoint const& remote)
        {
            env.app().getJobQueue().rendezvous();
            return resources.newInboundEndpoint(remote).balance() > 0;
        }

        std::set<beast::IP::Endpoint>
        targets()
        {
            return asSet(peerFinder.highway_targets(1000));
        }

        bool
        isBad(uint256 const& txid)
        {
            env.app().getJobQueue().rendezvous();
            return (env.app().getHashRouter().getFlags(txid) &
                    HashRouterFlags::BAD) == HashRouterFlags::BAD;
        }
    };

    void
    testDisabled()
    {
        testcase("disabled");
        using namespace jtx;
        Fixture f(*this, false);
        auto const remote = ep("203.0.113.1:51235");

        // Nothing is learned or sent while the highway is disabled
        f.deliver(xush::encodePeers({ep("8.8.8.8:51235")}), remote);
        BEAST_EXPECT(f.targets().empty());

        Sink sink(boost::asio::ip::make_address("127.0.0.1"));
        f.peerFinder.addFixedPeer("sink", {sink.endpoint()});
        BEAST_EXPECT(f.targets().empty());

        Account const alice("alice");
        f.env.fund(XRP(10000), alice);
        f.env.close();

        Buffer const blob(64);
        f.overlay.publishTxXUSH(slice(blob), uint256(1));
        BEAST_EXPECT(!sink.receive(std::chrono::milliseconds(200)));
    }

    void
    testPeers()
    {
        testcase("XUSHPEER");
        Fixture f(*this, true);
        auto const remote = ep("203.0.113.2:51235");

        BEAST_EXPECT(f.targets().empty());

        // Advertised endpoints are only candidates until a peer connection
        // names them
        f.deliver(
            xush::encodePeers({ep("8.8.8.8:51235"), ep("1.1.1.1:51235")}),
            remote);
        BEAST_EXPECT(f.targets().empty());
        BEAST_EXPECT(f.peerFinder.highway_candidates() == 2);
        f.peerFinder.onRedirects(
            beast::IP::to_asio_endpoint(ep("8.8.4.4:51235")),
            {beast::IP::to_asio_endpoint(ep("8.8.8.8:51235")),
             beast::IP::to_asio_endpoint(ep("1.1.1.1:51235"))});
        BEAST_EXPECT(
            f.targets() == asSet({ep("8.8.8.8:51235"), ep("1.1.1.1:51235")}));

        // Unknown datagram types are ignored
        f.deliver(Buffer("XUSHPING", 8), remote);
        BEAST_EXPECT(f.penalties(remote) == 0);

        // A malformed advertisement is dropped, and nobody is charged
        Buffer malformed(xush::tagSize + 2);
        std::memcpy(malformed.data(), "XUSHPEER\x05\x00", malformed.size());
        f.deliver(malformed, remote);
        BEAST_EXPECT(f.penalties(remote) == 0);
        BEAST_EXPECT(!f.resourceCharged(remote));
        BEAST_EXPECT(f.targets().size() == 2);
    }

    void
    testTransaction()
    {
        testcase("XUSHTXNF transaction");
        using namespace jtx;
        Fixture f(*this, true);
        auto& env = f.env;
        auto const remote = ep("203.0.113.3:51235");

        Account const alice("alice");
        Account const bob("bob");
        env.fund(XRP(10000), alice, bob);
        env.close();

        auto const jt = env.jt(pay(alice, bob, XRP(100)));
        auto const txid = jt.stx->getTransactionID();

        // Fragments arrive out of order and are reassembled
        auto datagrams = xush::encodeTxn(slice(serialize(*jt.stx)), txid, 40);
        BEAST_EXPECT(datagrams.size() > 2);
        std::reverse(datagrams.begin(), datagrams.end());
        f.deliver(datagrams, remote);
        env.app().getJobQueue().rendezvous();

        BEAST_EXPECT(!f.isBad(txid));
        env.close();
        BEAST_EXPECT(env.balance(bob) == XRP(10100));

        // Delivering it again is harmless
        f.deliver(datagrams, remote);
        env.app().getJobQueue().rendezvous();
        env.close();
        BEAST_EXPECT(env.balance(bob) == XRP(10100));
    }

    void
    testBadTransactions()
    {
        testcase("XUSHTXNF bad transactions");
        using namespace jtx;
        Fixture f(*this, true);
        auto& env = f.env;
        Account const alice("alice");
        Account const bob("bob");
        env.fund(XRP(10000), alice, bob);
        env.close();

        auto const good = env.jt(pay(alice, bob, XRP(100)));
        auto const blob = serialize(*good.stx);
        auto const txid = good.stx->getTransactionID();

        // Delivers datagrams from an address of their own, since penalties add
        // up and silence a source. Returns what the source was penalized.
        int n = 0;
        auto penalty = [&](std::vector<Buffer> const& datagrams) {
            auto const from =
                ep("203.0.113." + std::to_string(100 + n++) + ":51235");
            f.deliver(datagrams, from);
            auto const p = f.penalties(from);
            BEAST_EXPECT(!f.resourceCharged(from));
            return p;
        };

        // The ID in the header must match the transaction
        BEAST_EXPECT(penalty(xush::encodeTxn(slice(blob), uint256(1))) >= 400);
        BEAST_EXPECT(!f.isBad(txid));

        // Garbage that doesn't parse as a transaction
        std::string const garbage("garbage");
        BEAST_EXPECT(
            penalty(xush::encodeTxn(makeSlice(garbage), uint256(2))) >= 400);

        // Fragments of one transaction that disagree with each other are
        // dropped, and nobody is charged
        BEAST_EXPECT(
            penalty(
                {xush::encodeTxn(slice(blob), uint256(3), 40).front(),
                 xush::encodeTxn(slice(blob), uint256(3), 60).front()}) == 0);

        // So is a malformed fragment
        BEAST_EXPECT(penalty({Buffer("XUSHTXNF", 8)}) == 0);

        // Pseudo-transactions are never accepted
        auto const pseudo = pseudoTx();
        BEAST_EXPECT(
            penalty(xush::encodeTxn(
                slice(serialize(pseudo)), pseudo.getTransactionID())) >= 2000);

        // An expired transaction is remembered as bad
        auto const expired =
            env.jt(pay(alice, bob, XRP(100)), last_ledger_seq(1));
        auto const expiredId = expired.stx->getTransactionID();
        BEAST_EXPECT(
            penalty(xush::encodeTxn(
                slice(serialize(*expired.stx)), expiredId)) >= 150);
        BEAST_EXPECT(f.isBad(expiredId));

        // A badly signed transaction is remembered as bad
        auto corrupted = good.stx->getJson(JsonOptions::none);
        corrupted[jss::TxnSignature] = std::string(128, '0');
        STTx const badSig(parse(corrupted));
        auto const badSigId = badSig.getTransactionID();
        auto const badSigDatagrams =
            xush::encodeTxn(slice(serialize(badSig)), badSigId);
        BEAST_EXPECT(penalty(badSigDatagrams) >= 2000);
        BEAST_EXPECT(f.isBad(badSigId));

        // A known bad transaction is charged for again
        BEAST_EXPECT(penalty(badSigDatagrams) >= 150);

        env.close();
        BEAST_EXPECT(env.balance(bob) == XRP(10000));
    }

    void
    testJsonTxRefused()
    {
        testcase("XUSHTXNF JsonTx before activation");
        using namespace jtx;
        Fixture f(*this, true, testable_amendments() - featureJsonTx);
        auto& env = f.env;
        auto const remote = ep("203.0.113.8:51235");
        Account const alice("alice"), bob("bob");
        env.fund(XRP(10000), alice, bob);
        env.close();

        auto const good = env.jt(pay(alice, bob, XRP(100)));
        auto json = good.stx->getJson(JsonOptions::none);
        json[sfJsonTxDelta.fieldName] = "010004";
        STTx const tx(parse(json));
        auto const txid = tx.getTransactionID();
        f.deliver(xush::encodeTxn(slice(serialize(tx)), txid), remote);
        BEAST_EXPECT(!f.isBad(txid));
        BEAST_EXPECT(f.penalties(remote) < 2000);
    }

    void
    testPenalizedSource()
    {
        testcase("penalized source");
        Fixture f(*this, true);
        auto const remote = ep("203.0.113.5:51235");

        // Penalties past its burst silence a source on the highway
        Buffer blob(64);
        std::memset(blob.data(), 0, blob.size());
        for (int i = 0; i < 40; ++i)
            f.deliver(xush::encodeTxn(slice(blob), uint256(1)), remote);
        BEAST_EXPECT(
            f.penalties(remote) >
            static_cast<std::uint64_t>(xush::SourceLimiter::defaultBurst));

        f.deliver(xush::encodePeers({ep("8.8.8.8:51235")}), remote);
        BEAST_EXPECT(f.peerFinder.highway_candidates() == 0);

        // Other sources are not affected
        f.deliver(
            xush::encodePeers({ep("8.8.8.8:51235")}), ep("203.0.113.6:51235"));
        BEAST_EXPECT(f.peerFinder.highway_candidates() == 1);
    }

    // Datagrams are accounted for on the highway only: they change nothing for
    // peer connections and RPC clients at the address they claim to be from
    void
    testSeparateAccounting()
    {
        testcase("separate accounting");
        Fixture f(*this, true);
        auto const remote = ep("198.51.100.7:40000");

        Buffer fragment(xush::txnHeaderSize);
        std::memset(fragment.data(), 0, fragment.size());
        std::memcpy(fragment.data(), "XUSHTXNF", xush::tagSize);
        Buffer peers(xush::tagSize + 2);
        std::memcpy(peers.data(), "XUSHPEER\x05\x00", peers.size());
        Buffer blob(64);
        std::memset(blob.data(), 0, blob.size());
        for (int i = 0; i < 20; ++i)
        {
            f.deliver(fragment, remote);
            f.deliver(peers, remote);
            f.deliver(xush::encodeTxn(slice(blob), uint256(1)), remote);
        }
        BEAST_EXPECT(f.penalties(remote) > 0);

        auto usage = f.resources.newInboundEndpoint(ep("198.51.100.7:51235"));
        BEAST_EXPECT(!usage.disconnect(f.env.journal));
        BEAST_EXPECT(usage.balance() == 0);
    }

    // An address is one source, whatever port its datagrams come from
    void
    testSources()
    {
        testcase("sources");
        Fixture f(*this, true);
        auto const& sources = f.overlay.xushSources();
        BEAST_EXPECT(sources.size() == 0);
        f.deliver(Buffer("XUSHPING", 8), ep("203.0.113.9:51235"));
        f.deliver(Buffer("XUSHPING", 8), ep("203.0.113.9:51236"));
        BEAST_EXPECT(sources.size() == 1);
        f.deliver(Buffer("XUSHPING", 8), ep("203.0.113.10:51235"));
        BEAST_EXPECT(sources.size() == 2);
    }

    void
    testSourceLimiter()
    {
        testcase("source limiter");
        using namespace std::chrono_literals;
        using Limiter = xush::SourceLimiter;
        auto const t0 = Limiter::clock_type::now();
        auto const addr = [](char const* s) {
            return boost::asio::ip::make_address(s);
        };

        // A burst, then the rate
        Limiter l(10.0, 20.0, 4);
        auto const a = addr("203.0.113.1");
        int admitted = 0;
        for (int i = 0; i < 100; ++i)
            admitted += l.admit(a, t0) ? 1 : 0;
        BEAST_EXPECT(admitted == 20);
        admitted = 0;
        for (int i = 0; i < 100; ++i)
            admitted += l.admit(a, t0 + 1s) ? 1 : 0;
        BEAST_EXPECT(admitted == 10);

        // A penalty silences the source until it has refilled
        auto const b = addr("203.0.113.2");
        l.penalize(b, 40, t0);
        BEAST_EXPECT(l.penalties(b) == 40);
        BEAST_EXPECT(!l.admit(b, t0 + 2s));
        BEAST_EXPECT(l.admit(b, t0 + 3s));

        // An IPv6 /64 is one source; a v4-mapped address is the v4 address
        l.penalize(addr("2001:db8::1"), 100, t0);
        BEAST_EXPECT(!l.admit(addr("2001:db8::2"), t0));
        BEAST_EXPECT(l.penalties(addr("2001:db8::2")) == 100);
        BEAST_EXPECT(l.penalties(addr("::ffff:203.0.113.2")) == 40);

        // The table is bounded: idle sources make room, busy ones are kept
        BEAST_EXPECT(l.size() == 3);
        BEAST_EXPECT(l.admit(addr("10.0.0.1"), t0));
        BEAST_EXPECT(!l.admit(addr("10.0.0.2"), t0));
        BEAST_EXPECT(l.size() == 4);

        BEAST_EXPECT(l.admit(addr("10.0.0.2"), t0 + 60s));
        BEAST_EXPECT(l.size() == 1);

        // A full table is swept at most once per sweepInterval
        Limiter m(1000.0, 10.0, 1);
        BEAST_EXPECT(m.admit(a, t0));
        BEAST_EXPECT(!m.admit(b, t0));
        BEAST_EXPECT(!m.admit(b, t0 + Limiter::sweepInterval / 2));
        BEAST_EXPECT(m.admit(b, t0 + Limiter::sweepInterval));
    }

    void
    testPublish()
    {
        testcase("publish");
        using namespace jtx;
        Fixture f(*this, true);
        auto& env = f.env;

        Account const alice("alice");
        Account const bob("bob");
        env.fund(XRP(10000), alice, bob);
        env.close();

        Sink sink4(boost::asio::ip::make_address("127.0.0.1"));
        f.peerFinder.addFixedPeer("sink4", {sink4.endpoint()});

        std::optional<Sink> sink6;
        try
        {
            sink6.emplace(boost::asio::ip::make_address("::1"));
            f.peerFinder.addFixedPeer("sink6", {sink6->endpoint()});
        }
        catch (std::exception const&)
        {
            log << "IPv6 loopback unavailable, skipping" << std::endl;
        }

        // A transaction relayed by NetworkOPs is published on the highway
        env(pay(alice, bob, XRP(100)));
        auto const stx = env.tx();
        auto const blob = serialize(*stx);

        auto check = [&](Sink& sink) {
            auto const d = sink.receive(xush::MessageType::txn);
            if (!BEAST_EXPECT(d))
                return;
            auto const fragment = xush::decodeTxnFragment(makeSlice(*d));
            if (!BEAST_EXPECT(fragment))
                return;
            BEAST_EXPECT(fragment->txid == stx->getTransactionID());
            BEAST_EXPECT(fragment->count == 1);
            BEAST_EXPECT(fragment->payload == slice(blob));
        };
        check(sink4);
        if (sink6)
            check(*sink6);

        // Large transactions are fragmented
        Buffer big(5000);
        for (std::size_t i = 0; i < big.size(); ++i)
            big.data()[i] = static_cast<std::uint8_t>(i);
        f.overlay.publishTxXUSH(slice(big), uint256(7));

        xush::Reassembler reassembler;
        std::optional<Buffer> rebuilt;
        while (!rebuilt)
        {
            auto const d = sink4.receive(xush::MessageType::txn);
            if (!BEAST_EXPECT(d))
                break;
            auto const fragment = xush::decodeTxnFragment(makeSlice(*d));
            if (!BEAST_EXPECT(fragment && fragment->txid == uint256(7)))
                break;
            auto result = reassembler.add(
                sink4.endpoint(),
                *fragment,
                xush::Reassembler::clock_type::now());
            if (result.status == xush::Reassembler::Status::complete)
                rebuilt = std::move(result.txn);
        }
        BEAST_EXPECT(rebuilt && *rebuilt == big);

        // Transactions too large for the highway are not sent
        Buffer const huge(xush::maxTxnSize + 1);
        f.overlay.publishTxXUSH(slice(huge), uint256(8));
        f.overlay.publishTxXUSH(slice(big), uint256(9));
        auto const d = sink4.receive(xush::MessageType::txn);
        if (BEAST_EXPECT(d))
        {
            auto const fragment = xush::decodeTxnFragment(makeSlice(*d));
            BEAST_EXPECT(fragment && fragment->txid == uint256(9));
        }
    }

    void
    testSendPeers()
    {
        testcase("advertise");
        Fixture f(*this, true);

        Sink sink(boost::asio::ip::make_address("127.0.0.1"));
        f.peerFinder.addFixedPeer("sink", {sink.endpoint()});

        // Endpoints learned from peer connections are advertised to targets
        // once per second, but fixed peers and candidates are never
        // advertised.
        f.peerFinder.add_highway_peers({ep("9.9.9.9:51235")});
        f.peerFinder.onRedirects(
            beast::IP::to_asio_endpoint(ep("8.8.4.4:51235")),
            {beast::IP::to_asio_endpoint(ep("8.8.8.8:51235"))});

        auto const d = sink.receive(xush::MessageType::peers);
        if (!BEAST_EXPECT(d))
            return;
        auto const endpoints = xush::decodePeers(makeSlice(*d));
        BEAST_EXPECT(
            endpoints && asSet(*endpoints) == asSet({ep("8.8.8.8:51235")}));
    }

public:
    void
    run() override
    {
        testDisabled();
        testPeers();
        testTransaction();
        testBadTransactions();
        testJsonTxRefused();
        testPenalizedSource();
        testSeparateAccounting();
        testSources();
        testSourceLimiter();
        testPublish();
        testSendPeers();
    }
};

BEAST_DEFINE_TESTSUITE(OverlayXUSH, overlay, ripple);

}  // namespace test
}  // namespace ripple
