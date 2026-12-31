#include <test/jtx.h>

#include <xrpld/app/misc/HashRouter.h>
#include <xrpld/core/JobQueue.h>
#include <xrpld/core/TimeKeeper.h>
#include <xrpld/overlay/Message.h>
#include <xrpld/overlay/detail/OverlayImpl.h>
#include <xrpld/overlay/detail/PeerImp.h>

#include <xrpl/basics/make_SSLContext.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/protocol/STValidation.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/digest.h>
#include <xrpl/protocol/messages.h>

#include <memory>

namespace ripple {
namespace test {

class TMValidation_test : public beast::unit_test::suite
{
    using socket_type = boost::asio::ip::tcp::socket;
    using middle_type = boost::beast::tcp_stream;
    using stream_type = boost::beast::ssl_stream<middle_type>;

    // A peer that sends nothing.
    class PeerTest : public PeerImp
    {
    public:
        PeerTest(
            Application& app,
            Peer::id_t id,
            std::shared_ptr<PeerFinder::Slot> const& slot,
            http_request_type&& request,
            PublicKey const& publicKey,
            ProtocolVersion protocol,
            Resource::Consumer consumer,
            std::unique_ptr<TMValidation_test::stream_type>&& stream_ptr,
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
        send(std::shared_ptr<Message> const&) override
        {
        }
    };

    std::shared_ptr<boost::asio::ssl::context> context_ = make_SSLContext("");

    std::shared_ptr<PeerTest>
    makePeer(jtx::Env& env, Peer::id_t id)
    {
        auto& overlay = dynamic_cast<OverlayImpl&>(env.app().overlay());
        http_request_type request;
        auto stream_ptr = std::make_unique<stream_type>(
            socket_type(env.app().getIOContext()), *context_);
        beast::IP::Endpoint const local(
            boost::asio::ip::make_address("172.16.0.1"));
        beast::IP::Endpoint const remote(
            boost::asio::ip::make_address("172.16.1.1"));
        PublicKey const key(std::get<0>(randomKeyPair(KeyType::ed25519)));
        auto consumer = overlay.resourceManager().newInboundEndpoint(remote);
        auto [slot, _] = overlay.peerFinder().new_inbound_slot(local, remote);
        auto peer = std::make_shared<PeerTest>(
            env.app(),
            id,
            slot,
            std::move(request),
            key,
            ProtocolVersion{2, 2},
            consumer,
            std::move(stream_ptr),
            overlay);
        overlay.add_active(peer);
        return peer;
    }

    void
    testSuppressionKey()
    {
        testcase("Suppression key does not depend on the encoding");

        jtx::Env env{*this};
        Peer::id_t const peerId = 1;
        auto peer = makePeer(env, peerId);

        auto const [pk, sk] = randomKeyPair(KeyType::secp256k1);
        STValidation const validation(
            env.app().timeKeeper().closeTime(),
            pk,
            sk,
            calcNodeID(pk),
            [](STValidation& v) {
                v.setFieldH256(sfLedgerHash, uint256{1});
                v.setFieldU32(sfLedgerSequence, 1);
            });
        Blob const canonical = validation.getSerialized();

        // The same validation, with a no-op field marker in front.
        Blob encoded{0x99};
        encoded.insert(encoded.end(), canonical.begin(), canonical.end());

        auto message = std::make_shared<protocol::TMValidation>();
        message->set_validation(encoded.data(), encoded.size());
        peer->onMessage(message);
        env.app().getJobQueue().rendezvous();

        // The peer is recorded under the key of the canonical encoding only.
        auto& router = env.app().getHashRouter();
        BEAST_EXPECT(!router.addSuppressionPeer(
            sha512Half(makeSlice(canonical)), peerId + 1));
        BEAST_EXPECT(router.addSuppressionPeer(
            sha512Half(makeSlice(encoded)), peerId + 1));
    }

public:
    void
    run() override
    {
        testSuppressionKey();
    }
};

BEAST_DEFINE_TESTSUITE(TMValidation, overlay, ripple);

}  // namespace test
}  // namespace ripple
