#include <test/jtx.h>
#include <test/jtx/Env.h>

#include <xrpld/nodestore/NodeObject.h>
#include <xrpld/overlay/Message.h>
#include <xrpld/overlay/detail/OverlayImpl.h>
#include <xrpld/overlay/detail/PeerImp.h>
#include <xrpld/overlay/detail/Tuning.h>
#include <xrpld/peerfinder/detail/SlotImp.h>

#include <xrpl/basics/make_SSLContext.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/protocol/digest.h>
#include <xrpl/protocol/messages.h>

#include <chrono>
#include <optional>
#include <string>
#include <thread>

namespace xrpl {
namespace test {

using namespace ripple::test::jtx;

/**
 * Test for TMGetObjectByHash reply size limiting.
 *
 * This verifies the fix that limits TMGetObjectByHash replies to
 * Tuning::hardMaxReplyNodes to prevent excessive memory usage and
 * potential DoS attacks from peers requesting large numbers of objects.
 */
class TMGetObjectByHash_test : public beast::unit_test::suite
{
    using middle_type = boost::beast::tcp_stream;
    using stream_type = boost::beast::ssl_stream<middle_type>;
    using socket_type = boost::asio::ip::tcp::socket;
    using shared_context = std::shared_ptr<boost::asio::ssl::context>;
    /**
     * Test peer that captures sent messages for verification.
     */
    class PeerTest : public PeerImp
    {
    public:
        PeerTest(
            Application& app,
            std::shared_ptr<PeerFinder::Slot> const& slot,
            http_request_type&& request,
            PublicKey const& publicKey,
            ProtocolVersion protocol,
            Resource::Consumer consumer,
            std::unique_ptr<TMGetObjectByHash_test::stream_type>&& stream_ptr,
            OverlayImpl& overlay)
            : PeerImp(
                  app,
                  id_++,
                  slot,
                  std::move(request),
                  publicKey,
                  protocol,
                  consumer,
                  std::move(stream_ptr),
                  overlay)
        {
        }

        ~PeerTest() = default;

        void
        run() override
        {
        }

        void
        send(std::shared_ptr<Message> const& m) override
        {
            if (m == messageToQueue_)
                PeerImp::send(m);
            else
                lastSentMessage_ = m;
        }

        std::shared_ptr<Message>
        getLastSentMessage() const
        {
            return lastSentMessage_;
        }

        // Synchronous test access to the JobQueue-dispatched processor.
        // The production path runs this on JtLedgerReq; tests need a
        // synchronous entry point to inspect the reply via send().
        // PeerImp::processGetObjectByHash is `protected` so the derived
        // test subclass can call it directly.
        void
        runProcessGetObjectByHash(
            std::shared_ptr<protocol::TMGetObjectByHash> const& m)
        {
            processGetObjectByHash(m);
        }

        // Put a message on the real send queue. PeerImp::send reposts itself to
        // the strand with a virtual call, so send() has to let it through.
        void
        queueMessage(std::shared_ptr<Message> const& m)
        {
            messageToQueue_ = m;
            send(m);
        }

        std::size_t
        queuedBytes() const
        {
            return sendQueueBytes();
        }

        static void
        resetId()
        {
            id_ = 0;
        }

    private:
        inline static Peer::id_t id_ = 0;
        std::shared_ptr<Message> lastSentMessage_;
        std::shared_ptr<Message> messageToQueue_;
    };

    shared_context context_{make_SSLContext("")};
    ProtocolVersion protocolVersion_{1, 7};

    std::shared_ptr<PeerTest>
    createPeer(Env& env)
    {
        auto& overlay = dynamic_cast<OverlayImpl&>(env.app().overlay());
        boost::beast::http::request<boost::beast::http::dynamic_body> request;
        auto stream_ptr = std::make_unique<stream_type>(
            socket_type(env.app().getIOContext()), *context_);

        beast::IP::Endpoint local(
            boost::asio::ip::make_address("172.1.1.1"), 51235);
        beast::IP::Endpoint remote(
            boost::asio::ip::make_address("172.1.1.2"), 51235);

        PublicKey key(std::get<0>(randomKeyPair(KeyType::ed25519)));
        auto consumer = overlay.resourceManager().newInboundEndpoint(remote);
        auto [slot, _] = overlay.peerFinder().new_inbound_slot(local, remote);

        auto peer = std::make_shared<PeerTest>(
            env.app(),
            slot,
            std::move(request),
            key,
            protocolVersion_,
            consumer,
            std::move(stream_ptr),
            overlay);

        overlay.add_active(peer);
        return peer;
    }

    std::shared_ptr<protocol::TMGetObjectByHash>
    createRequest(size_t const numObjects, Env& env)
    {
        // Store objects in the NodeStore that will be found during the query
        auto& nodeStore = env.app().getNodeStore();

        // Create and store objects
        std::vector<uint256> hashes;
        hashes.reserve(numObjects);
        for (int i = 0; i < numObjects; ++i)
        {
            uint256 hash(sha512Half(i));
            hashes.push_back(hash);

            Blob data(100, static_cast<unsigned char>(i % 256));
            nodeStore.store(
                hotLEDGER,
                std::move(data),
                hash,
                nodeStore.earliestLedgerSeq());
        }

        // Create a request with more objects than hardMaxReplyNodes
        auto request = std::make_shared<protocol::TMGetObjectByHash>();
        request->set_type(protocol::TMGetObjectByHash_ObjectType_otLEDGER);
        request->set_query(true);

        for (int i = 0; i < numObjects; ++i)
        {
            auto object = request->add_objects();
            object->set_hash(hashes[i].data(), hashes[i].size());
            object->set_ledgerseq(i);
        }
        return request;
    }

    /**
     * Test that reply is limited to hardMaxReplyNodes when more objects
     * are requested than the limit allows.
     *
     * `onMessage(TMGetObjectByHash)` dispatches the generic-query path
     * to the JobQueue, so tests invoke the synchronous processor
     * directly via `runProcessGetObjectByHash`.
     */
    void
    testReplyLimit(size_t const numObjects, int const expectedReplySize)
    {
        testcase("Reply Limit");

        Env env(*this, [] {
            auto cfg = envconfig();
            cfg->section(ConfigSection::nodeDatabase()).set("type", "memory");
            return cfg;
        }());
        PeerTest::resetId();

        auto peer = createPeer(env);

        auto request = createRequest(numObjects, env);
        peer->runProcessGetObjectByHash(request);

        // Verify that a reply was sent
        auto sentMessage = peer->getLastSentMessage();
        BEAST_EXPECT(sentMessage != nullptr);

        // Parse the reply message
        auto const& buffer =
            sentMessage->getBuffer(compression::Compressed::Off);

        BEAST_EXPECT(buffer.size() > 6);
        // Skip the message header (6 bytes: 4 for size, 2 for type)
        protocol::TMGetObjectByHash reply;
        BEAST_EXPECT(
            reply.ParseFromArray(buffer.data() + 6, buffer.size() - 6) == true);

        // Verify the reply is limited to expectedReplySize
        BEAST_EXPECT(reply.objects_size() == expectedReplySize);
    }

    /**
     * Send an oversized request through `onMessage`. By default it is
     * rejected without a reply. With `[overlay] legacy_get_object_by_hash`
     * it is served in full, synchronously, as before the limits existed.
     */
    void
    testOversizedOnMessage(bool const legacy)
    {
        testcase(legacy ? "Oversized, legacy" : "Oversized");

        Env env(*this, [legacy] {
            auto cfg = envconfig();
            cfg->section(ConfigSection::nodeDatabase()).set("type", "memory");
            cfg->LEGACY_GET_OBJECT_BY_HASH = legacy;
            return cfg;
        }());
        PeerTest::resetId();

        auto peer = createPeer(env);

        int const numObjects = static_cast<int>(Tuning::hardMaxReplyNodes) + 1;
        auto request = createRequest(numObjects, env);
        request->set_seq(7);

        auto const size = request->ByteSizeLong();
        peer->onMessageBegin(
            protocol::mtGET_OBJECTS, request, size, size, false);
        peer->onMessage(request);
        // Taken before the job queue runs: legacy replies on this thread.
        auto const sentMessage = peer->getLastSentMessage();
        env.app().getJobQueue().rendezvous();
        peer->onMessageEnd(protocol::mtGET_OBJECTS, request);

        if (!legacy)
        {
            BEAST_EXPECT(peer->getLastSentMessage() == nullptr);
            return;
        }

        if (!BEAST_EXPECT(sentMessage != nullptr))
            return;
        auto const& buffer =
            sentMessage->getBuffer(compression::Compressed::Off);
        protocol::TMGetObjectByHash reply;
        BEAST_EXPECT(
            buffer.size() > 6 &&
            reply.ParseFromArray(buffer.data() + 6, buffer.size() - 6));
        BEAST_EXPECT(reply.objects_size() == numObjects);
        BEAST_EXPECT(reply.seq() == 7);
    }

    /**
     * Parse the last reply `peer` sent.
     */
    std::optional<protocol::TMGetObjectByHash>
    lastReply(PeerTest const& peer)
    {
        auto const sentMessage = peer.getLastSentMessage();
        if (!BEAST_EXPECT(sentMessage != nullptr))
            return std::nullopt;
        auto const& buffer =
            sentMessage->getBuffer(compression::Compressed::Off);
        protocol::TMGetObjectByHash reply;
        if (!BEAST_EXPECT(
                buffer.size() > 6 &&
                reply.ParseFromArray(buffer.data() + 6, buffer.size() - 6)))
            return std::nullopt;
        return reply;
    }

    /**
     * A hash listed more than once is served once, and its repeats are billed
     * as misses.
     */
    void
    testRepeatedHashes()
    {
        testcase("Repeated hashes");

        Env env(*this, [] {
            auto cfg = envconfig();
            cfg->section(ConfigSection::nodeDatabase()).set("type", "memory");
            return cfg;
        }());
        PeerTest::resetId();

        auto peer = createPeer(env);

        auto& nodeStore = env.app().getNodeStore();
        uint256 const hash(sha512Half(std::string("repeated object")));
        nodeStore.store(
            hotLEDGER, Blob(4096, 0xAB), hash, nodeStore.earliestLedgerSeq());

        auto request = std::make_shared<protocol::TMGetObjectByHash>();
        request->set_type(protocol::TMGetObjectByHash_ObjectType_otLEDGER);
        request->set_query(true);
        int const listed = static_cast<int>(Tuning::hardMaxReplyNodes);
        for (int i = 0; i < listed; ++i)
            request->add_objects()->set_hash(hash.data(), hash.size());

        peer->runProcessGetObjectByHash(request);

        if (auto const reply = lastReply(*peer))
            BEAST_EXPECT(reply->objects_size() == 1);

        // Billed as misses, the repeats raise the balance by about 3100; billed
        // as hits, by about 415. Leave room for the balance to decay.
        beast::IP::Endpoint const remote(
            boost::asio::ip::make_address("172.1.1.2"), 51235);
        auto consumer = dynamic_cast<OverlayImpl&>(env.app().overlay())
                            .resourceManager()
                            .newInboundEndpoint(remote);
        BEAST_EXPECT(consumer.balance() >= 1500);
    }

    /**
     * Distinct objects are served until the reply holds softMaxReplyBytes,
     * counting the index echoed with each one.
     */
    void
    testReplyBudget()
    {
        testcase("Reply budget");

        Env env(*this, [] {
            auto cfg = envconfig();
            cfg->section(ConfigSection::nodeDatabase()).set("type", "memory");
            return cfg;
        }());
        PeerTest::resetId();

        auto peer = createPeer(env);

        auto& nodeStore = env.app().getNodeStore();
        std::size_t const dataBytes = 48 * 1024;
        std::size_t const indexBytes = 16 * 1024;
        int const expected = static_cast<int>(
            Tuning::softMaxReplyBytes / (dataBytes + indexBytes));

        auto request = std::make_shared<protocol::TMGetObjectByHash>();
        request->set_type(protocol::TMGetObjectByHash_ObjectType_otLEDGER);
        request->set_query(true);
        for (int i = 0; i < 2 * expected; ++i)
        {
            uint256 const hash(sha512Half(i, std::string("budget")));
            nodeStore.store(
                hotLEDGER,
                Blob(dataBytes, static_cast<unsigned char>(i % 256)),
                hash,
                nodeStore.earliestLedgerSeq());
            auto object = request->add_objects();
            object->set_hash(hash.data(), hash.size());
            object->set_nodeid(std::string(indexBytes, 'n'));
        }

        peer->runProcessGetObjectByHash(request);

        if (auto const reply = lastReply(*peer))
            BEAST_EXPECT(reply->objects_size() == expected);
    }

    /**
     * Queries are not served while the messages waiting to be sent hold
     * dropSendQueueBytes, however few they are. This holds in legacy mode too.
     */
    void
    testSendQueueBytes(bool const legacy)
    {
        testcase(legacy ? "Send queue bytes, legacy" : "Send queue bytes");

        Env env(*this, [legacy] {
            auto cfg = envconfig();
            cfg->section(ConfigSection::nodeDatabase()).set("type", "memory");
            cfg->LEGACY_GET_OBJECT_BY_HASH = legacy;
            return cfg;
        }());
        PeerTest::resetId();

        auto peer = createPeer(env);
        auto request = createRequest(1, env);

        protocol::TMGetObjectByHash large;
        large.set_type(protocol::TMGetObjectByHash_ObjectType_otLEDGER);
        large.set_query(false);
        large.add_objects()->set_data(
            std::string(Tuning::dropSendQueueBytes / 2, 'x'));
        auto const message =
            std::make_shared<Message>(large, protocol::mtGET_OBJECTS);

        // The queue is filled on the peer's strand. The peer's socket is not
        // open, so nothing leaves it.
        auto const queue = [&](std::size_t const expected) {
            using namespace std::chrono_literals;
            peer->queueMessage(message);
            for (int i = 0; i < 1000 && peer->queuedBytes() < expected; ++i)
                std::this_thread::sleep_for(10ms);
            return BEAST_EXPECT(peer->queuedBytes() == expected);
        };

        if (!queue(message->getBufferSize()))
            return;
        peer->runProcessGetObjectByHash(request);
        auto const served = peer->getLastSentMessage();
        BEAST_EXPECT(served != nullptr);

        if (!queue(2 * message->getBufferSize()))
            return;
        peer->runProcessGetObjectByHash(request);
        BEAST_EXPECT(peer->getLastSentMessage() == served);
    }

    void
    run() override
    {
        int const limit = static_cast<int>(Tuning::hardMaxReplyNodes);
        testReplyLimit(limit + 1, limit);
        testReplyLimit(limit, limit);
        testReplyLimit(limit - 1, limit - 1);
        testOversizedOnMessage(false);
        testOversizedOnMessage(true);
        testRepeatedHashes();
        testReplyBudget();
        testSendQueueBytes(false);
        testSendQueueBytes(true);
    }
};

BEAST_DEFINE_TESTSUITE(TMGetObjectByHash, overlay, xrpl);

}  // namespace test
}  // namespace xrpl
