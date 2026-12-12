#include <test/jtx.h>

#include <xrpld/overlay/Compression.h>
#include <xrpld/overlay/Message.h>
#include <xrpld/overlay/PeerRequests.h>
#include <xrpld/overlay/detail/Budget.h>
#include <xrpld/overlay/detail/OverlayImpl.h>
#include <xrpld/overlay/detail/PeerImp.h>
#include <xrpld/overlay/detail/RepeatFilter.h>
#include <xrpld/overlay/detail/Tuning.h>
#include <xrpld/shamap/SHAMapNodeID.h>

#include <xrpl/basics/chrono.h>
#include <xrpl/basics/make_SSLContext.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/protocol/messages.h>
#include <xrpl/resource/Fees.h>

#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace ripple {
namespace test {

class TMGetLedger_test : public beast::unit_test::suite
{
    using socket_type = boost::asio::ip::tcp::socket;
    using middle_type = boost::beast::tcp_stream;
    using stream_type = boost::beast::ssl_stream<middle_type>;

    // A peer that records what it sends and what it is charged. Its job-queue
    // work may run on another thread, so both are guarded.
    class PeerTest : public PeerImp
    {
    public:
        std::mutex mutable mutex;
        std::vector<std::shared_ptr<Message>> sent;
        std::vector<Resource::Charge> charges;

        PeerTest(
            Application& app,
            Peer::id_t id,
            std::shared_ptr<PeerFinder::Slot> const& slot,
            http_request_type&& request,
            PublicKey const& publicKey,
            ProtocolVersion protocol,
            Resource::Consumer consumer,
            std::unique_ptr<TMGetLedger_test::stream_type>&& stream_ptr,
            OverlayImpl& overlay)
            : PeerImp(
                  app,
                  id,
                  slot,
                  std::move(request),
                  publicKey,
                  protocol,
                  consumer,
                  std::move(stream_ptr),
                  overlay)
        {
        }

        void
        run() override
        {
        }

        void
        send(std::shared_ptr<Message> const& m) override
        {
            std::lock_guard lock(mutex);
            sent.push_back(m);
        }

        void
        charge(Resource::Charge const& fee, std::string const&) override
        {
            std::lock_guard lock(mutex);
            charges.push_back(fee);
        }

        bool
        charged(Resource::Charge const& fee) const
        {
            std::lock_guard lock(mutex);
            for (auto const& c : charges)
                if (c == fee)
                    return true;
            return false;
        }

        static Resource::Charge
        replyFee(std::size_t bytes)
        {
            return computeReplyBytesFee(bytes);
        }

        static Resource::Charge
        relayedFee(std::size_t nodeIds)
        {
            return computeRelayedRequestFee(nodeIds);
        }

        bool
        admit(Resource::Charge const& fee)
        {
            return admitRelayedRequest(fee);
        }

        bool
        hasAllowance() const
        {
            return hasRelayedAllowance();
        }

        Resource::Charge
        sendReply(std::shared_ptr<Message> const& reply)
        {
            return sendChargedReply(reply, "test");
        }

        std::size_t
        sentCount() const
        {
            std::lock_guard lock(mutex);
            return sent.size();
        }

        // Synchronous access to the JobQueue-dispatched processor.
        void
        runProcessLedgerRequest(std::shared_ptr<protocol::TMGetLedger> const& m)
        {
            processLedgerRequest(m);
        }
    };

    std::shared_ptr<boost::asio::ssl::context> context_ = make_SSLContext("");
    Peer::id_t peers_{0};

    std::shared_ptr<PeerTest>
    makePeer(jtx::Env& env)
    {
        // Each peer needs its own ID and remote address.
        auto const n = ++peers_;
        auto& overlay = dynamic_cast<OverlayImpl&>(env.app().overlay());
        http_request_type request;
        auto stream_ptr = std::make_unique<stream_type>(
            socket_type(env.app().getIOContext()), *context_);
        beast::IP::Endpoint const local(
            boost::asio::ip::make_address("172.16.0.1"));
        beast::IP::Endpoint const remote(
            boost::asio::ip::make_address("172.16.1." + std::to_string(n)));
        PublicKey const key(std::get<0>(randomKeyPair(KeyType::ed25519)));
        auto consumer = overlay.resourceManager().newInboundEndpoint(remote);
        auto [slot, _] = overlay.peerFinder().new_inbound_slot(local, remote);
        auto peer = std::make_shared<PeerTest>(
            env.app(),
            n,
            slot,
            std::move(request),
            key,
            ProtocolVersion{1, 7},
            consumer,
            std::move(stream_ptr),
            overlay);
        overlay.add_active(peer);
        return peer;
    }

    // A well-formed liTX_NODE request carrying `numNodeIds` root node IDs.
    static std::shared_ptr<protocol::TMGetLedger>
    createRequest(std::size_t numNodeIds)
    {
        auto request = std::make_shared<protocol::TMGetLedger>();
        request->set_itype(protocol::liTX_NODE);
        uint256 const ledgerHash{1};
        request->set_ledgerhash(ledgerHash.data(), ledgerHash.size());
        auto const rootNodeId = SHAMapNodeID{}.getRawString();
        for (std::size_t i = 0; i < numNodeIds; ++i)
            request->add_nodeids(rootNodeId);
        return request;
    }

    // Deliver `request` as the production dispatch does.
    static void
    deliver(PeerTest& peer, std::shared_ptr<protocol::TMGetLedger> const& m)
    {
        auto const size = m->ByteSizeLong();
        peer.onMessageBegin(protocol::mtGET_LEDGER, m, size, size, false);
        peer.onMessage(m);
        peer.onMessageEnd(protocol::mtGET_LEDGER, m);
    }

    void
    testNodeIdHardLimit(std::size_t numNodeIds, bool expectRejected)
    {
        testcase(
            "Node ID hard limit " + std::to_string(numNodeIds) +
            (expectRejected ? " rejected" : " accepted"));

        jtx::Env env{*this};
        auto peer = makePeer(env);
        deliver(*peer, createRequest(numNodeIds));
        // The accepted request's job may still be running.
        env.app().getJobQueue().rendezvous();

        // An over-limit request is charged feeInvalidData; an in-limit one is
        // not (its job may run concurrently and charge something else).
        BEAST_EXPECT(peer->charged(Resource::feeInvalidData) == expectRejected);
    }

    void
    testProcessLedgerRequestReplyCapped(std::size_t numNodeIds)
    {
        testcase(
            "Process ledger request reply capped " +
            std::to_string(numNodeIds));

        jtx::Env env{*this};
        env.close();
        auto peer = makePeer(env);

        auto request = createRequest(numNodeIds);
        request->clear_ledgerhash();
        request->set_itype(protocol::liAS_NODE);
        request->set_ltype(protocol::ltCLOSED);

        peer->runProcessLedgerRequest(request);

        std::shared_ptr<Message> sentMessage;
        {
            std::lock_guard lock(peer->mutex);
            if (!BEAST_EXPECT(peer->sent.size() == 1))
                return;
            sentMessage = peer->sent.front();
        }

        auto const& buffer =
            sentMessage->getBuffer(compression::Compressed::Off);
        if (!BEAST_EXPECT(buffer.size() > compression::headerBytes))
            return;
        protocol::TMLedgerData reply;
        BEAST_EXPECT(reply.ParseFromArray(
            buffer.data() + compression::headerBytes,
            static_cast<int>(buffer.size() - compression::headerBytes)));
        BEAST_EXPECT(reply.type() == protocol::liAS_NODE);
        BEAST_EXPECT(reply.nodes_size() > 0);
        BEAST_EXPECT(reply.nodes_size() <= Tuning::hardMaxReplyNodes);
    }

    void
    testBaseRequestListsNodeIds()
    {
        testcase("Ledger base request lists node IDs");

        jtx::Env env{*this};
        for (bool const relayed : {false, true})
        {
            auto peer = makePeer(env);
            auto request = createRequest(1);
            request->set_itype(protocol::liBASE);
            if (relayed)
                request->set_requestcookie(7);
            deliver(*peer, request);
            // Rejected unless relayed: an older relay forwards the node IDs of
            // its requester unchanged.
            BEAST_EXPECT(peer->charged(Resource::feeInvalidData) == !relayed);
        }
    }

    void
    testRepeatedNodeIdsServedOnce()
    {
        testcase("Repeated node IDs are served once");

        jtx::Env env{*this};
        env.close();

        auto const request = [&](std::size_t repeats, bool relayed) {
            auto r = createRequest(repeats);
            r->clear_ledgerhash();
            r->set_itype(protocol::liAS_NODE);
            r->set_ltype(protocol::ltCLOSED);
            r->set_querydepth(0);
            if (relayed)
                r->set_requestcookie(7);
            return r;
        };
        auto const replyNodes = [&](PeerTest& peer) -> int {
            std::lock_guard lock(peer.mutex);
            if (peer.sent.size() != 1)
                return -1;
            auto const& buffer =
                peer.sent.front()->getBuffer(compression::Compressed::Off);
            protocol::TMLedgerData reply;
            if (!reply.ParseFromArray(
                    buffer.data() + compression::headerBytes,
                    static_cast<int>(buffer.size() - compression::headerBytes)))
                return -1;
            return reply.nodes_size();
        };

        auto single = makePeer(env);
        single->runProcessLedgerRequest(request(1, false));
        BEAST_EXPECT(replyNodes(*single) == 1);
        BEAST_EXPECT(!single->charged(Resource::feeUselessData));

        auto repeated = makePeer(env);
        auto const m = request(5, false);
        repeated->runProcessLedgerRequest(m);
        BEAST_EXPECT(replyNodes(*repeated) == 1);
        BEAST_EXPECT(repeated->charged(Resource::feeUselessData));
        BEAST_EXPECT(m->nodeids_size() == 1);

        // A relayed request is served once too, but its sender is not charged.
        auto relayed = makePeer(env);
        relayed->runProcessLedgerRequest(request(5, true));
        BEAST_EXPECT(replyNodes(*relayed) == 1);
        BEAST_EXPECT(!relayed->charged(Resource::feeUselessData));
    }

    void
    testOversizedMessageNotSent()
    {
        testcase("Oversized message is not framed");

        protocol::TMLedgerData big;
        big.set_ledgerhash(std::string(32, 'a'));
        big.set_ledgerseq(1);
        big.set_type(protocol::liAS_NODE);
        big.add_nodes()->set_nodedata(
            std::string(std::size_t{compression::maxPayloadBytes} + 1, 'x'));
        Message const message(big, protocol::mtLEDGER_DATA);
        BEAST_EXPECT(message.oversized());
        BEAST_EXPECT(message.getBufferSize() == 0);
    }

    void
    testBudgetAndRepeatFilter()
    {
        testcase("Budget and RepeatFilter");

        Budget budget{10};
        BEAST_EXPECT(!budget.isExhausted());
        budget.spend(9);
        BEAST_EXPECT(!budget.isExhausted());
        budget.spend(5);
        BEAST_EXPECT(budget.isExhausted());
        BEAST_EXPECT(budget.spent() == 14);

        RepeatFilter<int, std::set<int>> filter;
        BEAST_EXPECT(filter.insert(1));
        BEAST_EXPECT(!filter.hasRepeats());
        BEAST_EXPECT(filter.insert(2));
        BEAST_EXPECT(!filter.insert(1));
        BEAST_EXPECT(filter.hasRepeats());
    }

    void
    testPeerRequests()
    {
        testcase("PeerRequests");

        using Requests = PeerRequests<int>;
        using Answer = Requests::Answer;
        using namespace std::chrono_literals;
        auto const timeout = Requests::timeout;

        {
            // Awaited up to the timeout, and taken once.
            TestStopwatch clock;
            Requests requests{clock};
            requests.add(1);
            clock.advance(timeout);
            BEAST_EXPECT(requests.take(1) == Answer::Awaited);
            BEAST_EXPECT(requests.take(1) == Answer::Unrequested);
        }
        {
            // Past its timeout a request is late for one more timeout.
            TestStopwatch clock;
            Requests requests{clock};
            requests.add(1);
            requests.add(2);
            clock.advance(timeout + 1s);
            BEAST_EXPECT(requests.take(1) == Answer::Late);
            BEAST_EXPECT(requests.take(1) == Answer::Unrequested);
            // Exactly one timeout past expiry is the last instant kept.
            clock.advance(timeout - 1s);
            BEAST_EXPECT(requests.take(2) == Answer::Late);
        }
        {
            // Forgotten after two timeouts.
            TestStopwatch clock;
            Requests requests{clock};
            requests.add(1);
            clock.advance(2 * timeout + 1s);
            BEAST_EXPECT(requests.take(1) == Answer::Unrequested);
        }
        {
            // Asking twice allows two replies, and pending replies are counted.
            TestStopwatch clock;
            Requests requests{clock};
            requests.add(1);
            requests.add(1);
            requests.add(2);
            BEAST_EXPECT(requests.pendingReplies() == 3);
            BEAST_EXPECT(
                requests.pendingReplies([](int key) { return key == 1; }) == 2);
            BEAST_EXPECT(requests.take(1) == Answer::Awaited);
            BEAST_EXPECT(requests.take(1) == Answer::Awaited);
            BEAST_EXPECT(requests.take(1) == Answer::Unrequested);
            BEAST_EXPECT(requests.pendingReplies() == 1);
        }
    }

    void
    testReplyAndRelayedFees()
    {
        testcase("Reply and relayed request fees");

        using Peer_ = PeerTest;
        auto const free = Tuning::freeReplyBytes;
        auto const unit = Tuning::replyBytesPerUnit;
        BEAST_EXPECT(Peer_::replyFee(0).cost() == 0);
        BEAST_EXPECT(Peer_::replyFee(free).cost() == 0);
        BEAST_EXPECT(Peer_::replyFee(free + 1).cost() == 1);
        BEAST_EXPECT(Peer_::replyFee(free + unit).cost() == 1);
        BEAST_EXPECT(Peer_::replyFee(free + unit + 1).cost() == 2);

        BEAST_EXPECT(
            Peer_::relayedFee(0).cost() == Tuning::relayedRequestBaseUnits);
        BEAST_EXPECT(
            Peer_::relayedFee(Tuning::relayedNodeIdsPerUnit).cost() ==
            Tuning::relayedRequestBaseUnits + 1);
    }

    void
    testRelayedRequestAdmission()
    {
        testcase("Relayed request admission");

        jtx::Env env{*this};

        // A relayed request pays a minimum, before it takes a job.
        {
            auto peer = makePeer(env);
            auto request = createRequest(3);
            request->set_requestcookie(7);
            deliver(*peer, request);
            BEAST_EXPECT(peer->charged(PeerTest::relayedFee(3)));
        }

        // Past the allowance a relayed request is dropped without a charge.
        {
            auto peer = makePeer(env);
            BEAST_EXPECT(peer->hasAllowance());
            BEAST_EXPECT(peer->admit(Resource::Charge{
                Tuning::maxRelayedBalance * Resource::decayWindowSeconds,
                "test"}));
            BEAST_EXPECT(!peer->hasAllowance());
            BEAST_EXPECT(!peer->admit(PeerTest::relayedFee(0)));

            auto request = createRequest(3);
            request->set_requestcookie(7);
            deliver(*peer, request);
            BEAST_EXPECT(!peer->charged(PeerTest::relayedFee(3)));

            // A request that is not relayed is unaffected.
            deliver(*peer, createRequest(3));
            BEAST_EXPECT(!peer->charged(Resource::feeInvalidData));
        }
    }

    // A request for the closed ledger's state root that would be answered.
    static std::shared_ptr<protocol::TMGetLedger>
    createAnswerable(std::size_t numNodeIds, bool relayed)
    {
        auto r = createRequest(numNodeIds);
        r->clear_ledgerhash();
        r->set_itype(protocol::liAS_NODE);
        r->set_ltype(protocol::ltCLOSED);
        if (relayed)
            r->set_requestcookie(7);
        return r;
    }

    void
    testRelayedOverHardLimit()
    {
        testcase("Relayed request over the node ID hard limit");

        jtx::Env env{*this};
        env.close();
        auto const over = std::size_t{Tuning::hardMaxReplyNodes} + 1;

        // Not charged as invalid data (an older relay forwards it unchanged),
        // but pays the relayed minimum, and no job is queued.
        auto peer = makePeer(env);
        deliver(*peer, createAnswerable(over, true));
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(!peer->charged(Resource::feeInvalidData));
        BEAST_EXPECT(
            peer->charged(PeerTest::relayedFee(Tuning::softMaxReplyNodes)));
        BEAST_EXPECT(peer->sentCount() == 0);

        // A request that is not relayed is still rejected.
        auto direct = makePeer(env);
        deliver(*direct, createAnswerable(over, false));
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(direct->charged(Resource::feeInvalidData));
        BEAST_EXPECT(direct->sentCount() == 0);

        // Control: a relayed request within the limit is answered.
        auto ok = makePeer(env);
        deliver(*ok, createAnswerable(1, true));
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(ok->sentCount() == 1);
    }

    void
    testRelayedOverAllowance()
    {
        testcase("Relayed request over the allowance");

        jtx::Env env{*this};
        env.close();
        auto peer = makePeer(env);
        BEAST_EXPECT(peer->admit(Resource::Charge{
            Tuning::maxRelayedBalance * Resource::decayWindowSeconds, "test"}));

        // No job is queued, and node IDs are not even read: an invalid one is
        // not charged.
        deliver(*peer, createAnswerable(1, true));
        auto bad = createAnswerable(1, true);
        bad->set_nodeids(0, "bad");
        deliver(*peer, bad);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(peer->sentCount() == 0);
        BEAST_EXPECT(!peer->charged(Resource::feeInvalidData));
    }

    void
    testUnrequestedLargeLedgerData()
    {
        testcase("Unrequested large relayed ledger data");

        jtx::Env env{*this};
        auto requester = makePeer(env);
        auto relay = makePeer(env);

        auto m = std::make_shared<protocol::TMLedgerData>();
        uint256 const hash{43};
        m->set_ledgerhash(hash.data(), hash.size());
        m->set_ledgerseq(1);
        m->set_type(protocol::liAS_NODE);
        m->set_requestcookie(requester->id());
        auto* node = m->add_nodes();
        node->set_nodeid(SHAMapNodeID{}.getRawString());
        node->set_nodedata(std::string(
            Tuning::freeReplyBytes + 1000 * Tuning::replyBytesPerUnit, 'x'));
        auto const size = m->ByteSizeLong();
        relay->onMessageBegin(protocol::mtLEDGER_DATA, m, size, size, false);
        relay->onMessage(m);
        relay->onMessageEnd(protocol::mtLEDGER_DATA, m);

        BEAST_EXPECT(requester->sentCount() == 0);
        auto const fee = PeerTest::replyFee(Message::totalSize(*m));
        BEAST_EXPECT(fee.cost() > Resource::feeUselessData.cost());
        BEAST_EXPECT(relay->charged(fee));
    }

    void
    testRelayedRoom()
    {
        testcase("Relayed request room");

        jtx::Env env{*this};
        auto relay = makePeer(env);

        auto const relayRequest = [&](Peer::id_t requester, int n) {
            uint256 const hash{static_cast<std::uint64_t>(requester * 100 + n)};
            return relay->addRelayedRequest(
                {requester, hash, protocol::liAS_NODE},
                PeerTest::relayedFee(0));
        };

        // One requester may await only so many replies.
        for (int n = 0; n < int(Tuning::maxRelayedRepliesPerRequester); ++n)
        {
            BEAST_EXPECT(relay->hasRelayedRequestRoom(10));
            BEAST_EXPECT(relayRequest(10, n));
        }
        BEAST_EXPECT(!relay->hasRelayedRequestRoom(10));
        BEAST_EXPECT(!relayRequest(10, 99));

        // Others still have room, until the replies awaited, each counted as a
        // full-size reply, fill the allowance.
        Peer::id_t requester = 11;
        while (relay->hasRelayedRequestRoom(requester))
        {
            for (int n = 0; n < int(Tuning::maxRelayedRepliesPerRequester); ++n)
                if (!relayRequest(requester, n))
                    break;
            ++requester;
            if (!BEAST_EXPECT(requester < 100))
                return;
        }
        BEAST_EXPECT(requester > 11);
        BEAST_EXPECT(!relay->hasRelayedRequestRoom(requester));
    }

    void
    testRelayedLedgerData()
    {
        testcase("Relayed ledger data");

        jtx::Env env{*this};
        auto requester = makePeer(env);
        auto relay = makePeer(env);

        uint256 const hash{42};
        auto const reply = [&] {
            auto m = std::make_shared<protocol::TMLedgerData>();
            m->set_ledgerhash(hash.data(), hash.size());
            m->set_ledgerseq(1);
            m->set_type(protocol::liAS_NODE);
            m->set_requestcookie(requester->id());
            auto* node = m->add_nodes();
            node->set_nodeid(SHAMapNodeID{}.getRawString());
            node->set_nodedata("data");
            return m;
        };
        auto const deliverReply = [&] {
            auto m = reply();
            auto const size = m->ByteSizeLong();
            relay->onMessageBegin(
                protocol::mtLEDGER_DATA, m, size, size, false);
            relay->onMessage(m);
            relay->onMessageEnd(protocol::mtLEDGER_DATA, m);
        };

        // Nothing was relayed to the peer, so its reply is dropped and charged.
        deliverReply();
        BEAST_EXPECT(requester->sentCount() == 0);
        BEAST_EXPECT(relay->charged(Resource::feeUselessData));

        // A reply to a request relayed to it is passed on, once.
        BEAST_EXPECT(relay->addRelayedRequest(
            {requester->id(), hash, protocol::liAS_NODE},
            PeerTest::relayedFee(0)));
        deliverReply();
        BEAST_EXPECT(requester->sentCount() == 1);
        deliverReply();
        BEAST_EXPECT(requester->sentCount() == 1);

        // A reply of another type, or for another requester, is not.
        BEAST_EXPECT(relay->addRelayedRequest(
            {requester->id() + 1000, hash, protocol::liAS_NODE},
            PeerTest::relayedFee(0)));
        BEAST_EXPECT(relay->addRelayedRequest(
            {requester->id(), hash, protocol::liTX_NODE},
            PeerTest::relayedFee(0)));
        deliverReply();
        BEAST_EXPECT(requester->sentCount() == 1);
    }

    void
    testChargedReply()
    {
        testcase("Reply charged by its size");

        jtx::Env env{*this};
        auto peer = makePeer(env);

        auto const send = [&](std::size_t nodeBytes) {
            protocol::TMLedgerData data;
            data.set_ledgerhash(std::string(32, 'a'));
            data.set_ledgerseq(1);
            data.set_type(protocol::liAS_NODE);
            data.add_nodes()->set_nodedata(std::string(nodeBytes, 'x'));
            auto const reply =
                std::make_shared<Message>(data, protocol::mtLEDGER_DATA);
            auto const fee = peer->sendReply(reply);
            BEAST_EXPECT(
                fee.cost() ==
                PeerTest::replyFee(reply->getBufferSize()).cost());
            return fee;
        };

        BEAST_EXPECT(send(1000).cost() == 0);
        BEAST_EXPECT(
            !peer->charged(PeerTest::replyFee(Tuning::freeReplyBytes + 1)));
        auto const big =
            send(Tuning::freeReplyBytes + 10 * Tuning::replyBytesPerUnit);
        BEAST_EXPECT(big.cost() > 0);
        BEAST_EXPECT(peer->charged(big));
        BEAST_EXPECT(peer->sentCount() == 2);
    }

    void
    run() override
    {
        testPeerRequests();
        testReplyAndRelayedFees();
        testRelayedRequestAdmission();
        testRelayedOverHardLimit();
        testRelayedOverAllowance();
        testUnrequestedLargeLedgerData();
        testRelayedRoom();
        testRelayedLedgerData();
        testChargedReply();
        testBaseRequestListsNodeIds();
        testRepeatedNodeIdsServedOnce();
        testOversizedMessageNotSent();
        testBudgetAndRepeatFilter();
        std::size_t const limit = Tuning::hardMaxReplyNodes;
        testNodeIdHardLimit(limit + 1, true);
        testNodeIdHardLimit(limit, false);
        testNodeIdHardLimit(limit - 1, false);
        testProcessLedgerRequestReplyCapped(limit);
    }
};

BEAST_DEFINE_TESTSUITE(TMGetLedger, overlay, ripple);

}  // namespace test
}  // namespace ripple
