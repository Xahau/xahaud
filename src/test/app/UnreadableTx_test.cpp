#include <test/jtx.h>
#include <test/jtx/Env.h>

#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/overlay/Cluster.h>
#include <xrpld/overlay/detail/Handshake.h>
#include <xrpld/overlay/detail/OverlayImpl.h>
#include <xrpld/overlay/detail/PeerImp.h>
#include <xrpld/peerfinder/detail/SlotImp.h>

#include <xrpl/basics/make_SSLContext.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/protocol/STPathSet.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

namespace ripple {
namespace test {

class UnreadableTx_test : public beast::unit_test::suite
{
    using socket_type = boost::asio::ip::tcp::socket;
    using middle_type = boost::beast::tcp_stream;
    using stream_type = boost::beast::ssl_stream<middle_type>;

    // Just enough of a peer to feed TMTransaction through the real
    // PeerImp::onMessage -> checkValidity path.
    struct FakePeer : PeerImp
    {
        FakePeer(
            Application& app,
            std::shared_ptr<PeerFinder::Slot> const& slot,
            http_request_type&& request,
            PublicKey const& key,
            Resource::Consumer consumer,
            std::unique_ptr<UnreadableTx_test::stream_type>&& stream_ptr,
            OverlayImpl& overlay)
            : PeerImp(
                  app,
                  1,
                  slot,
                  std::move(request),
                  key,
                  ProtocolVersion{1, 7},
                  consumer,
                  std::move(stream_ptr),
                  overlay)
        {
        }

        void
        send(std::shared_ptr<Message> const&) override
        {
        }
    };

    std::shared_ptr<boost::asio::ssl::context> context_{make_SSLContext("")};

    std::shared_ptr<FakePeer>
    addFakePeer(jtx::Env& env)
    {
        auto& overlay = dynamic_cast<OverlayImpl&>(env.app().overlay());
        boost::beast::http::request<boost::beast::http::dynamic_body> request;
        (void)request.insert(
            "X-Protocol-Ctl",
            makeFeaturesRequestHeader(false, false, false, false));
        auto stream_ptr = std::make_unique<stream_type>(
            socket_type(std::forward<boost::asio::io_context&>(
                env.app().getIOContext())),
            *context_);
        auto const local =
            beast::IP::Endpoint(boost::asio::ip::make_address("172.2.1.0"));
        auto const remote =
            beast::IP::Endpoint(boost::asio::ip::make_address("172.2.1.1"));
        PublicKey const key(std::get<0>(randomKeyPair(KeyType::ed25519)));
        auto const peer = std::make_shared<FakePeer>(
            env.app(),
            overlay.peerFinder().new_inbound_slot(local, remote).first,
            std::move(request),
            key,
            overlay.resourceManager().newInboundEndpoint(remote),
            std::move(stream_ptr),
            overlay);
        overlay.add_active(peer);
        return peer;
    }

    static void
    deliver(FakePeer& peer, Blob const& blob)
    {
        protocol::TMTransaction tm;
        tm.set_rawtransaction(blob.data(), blob.size());
        tm.set_status(protocol::tsNEW);
        tm.set_deferred(false);
        peer.onMessage(std::make_shared<protocol::TMTransaction>(tm));
    }

    static constexpr char const* reason =
        "Transaction does not round-trip its serialization.";

    // Nonzero placeholders; the STPathElement ctors would canonicalize
    // zero fields away, so the matching 20-byte runs are zeroed in the
    // wire blob afterwards.
    static constexpr std::uint8_t kA = 0xAB;  // account
    static constexpr std::uint8_t kI = 0xCD;  // issuer
    static constexpr std::uint8_t kC = 0xEF;  // currency
    static constexpr std::uint8_t kV = 0x11;  // valid, never zeroed

    template <class T>
    static T
    fill(std::uint8_t b)
    {
        T t;
        std::fill(t.begin(), t.end(), b);
        return t;
    }

    static STPathSet
    pathSet(std::vector<std::vector<STPathElement>> const& paths)
    {
        STPathSet ps;
        for (auto const& p : paths)
            ps.push_back(STPath(p));
        return ps;
    }

    struct Variant
    {
        char const* name;
        STPathSet paths;
        std::uint8_t zeroed;  // placeholder byte to zero on the wire
        bool reject;          // canonical form does not read back
    };

    static std::vector<Variant>
    variants()
    {
        using E = STPathElement;
        Currency const xrp;
        AccountID const none;
        auto const A = fill<AccountID>(kA);
        auto const I = fill<AccountID>(kI);
        auto const V = fill<AccountID>(kV);
        auto const C = fill<Currency>(kC);
        return {
            {"V1 01+zero account", pathSet({{E(A, xrp, none)}}), kA, true},
            {"V2 20+zero issuer", pathSet({{E(none, xrp, I)}}), kI, true},
            {"V3 [valid, 20+zero issuer]",
             pathSet({{E(V, xrp, none), E(none, xrp, I)}}),
             kI,
             true},
            {"V4 [valid] FF [01+zero]",
             pathSet({{E(V, xrp, none)}, {E(A, xrp, none)}}),
             kA,
             true},
            {"V5 31 zero account, real cur/iss",
             pathSet({{E(A, C, I)}}),
             kA,
             false},
            {"V6 10+zero currency",
             pathSet({{E(none, C, none, true)}}),
             kC,
             false},
        };
    }

    // Wire bytes of a signed IOU Payment alice -> carol (nonexistent, so
    // preclaim returns tecNO_DST before any path is examined) carrying
    // `paths`, signed over the parsed (canonical) form like a client that
    // signs what the server will sign.
    std::pair<Blob, uint256>
    makeTx(jtx::Env& env, STPathSet const& paths, std::uint8_t zeroed)
    {
        using namespace jtx;
        jtx::Account const alice{"alice"}, carol{"carol"};
        auto build = [&](Blob const* sig) {
            STObject tx{sfTransaction};
            tx.setFieldU16(sfTransactionType, ttPAYMENT);
            tx.setAccountID(sfAccount, alice.id());
            tx.setFieldAmount(sfFee, STAmount(XRPAmount(10)));
            tx.setFieldU32(sfSequence, env.seq(alice));
            tx.setFieldAmount(sfAmount, IOU(alice, to_currency("USD"))(10));
            tx.setAccountID(sfDestination, carol.id());
            tx.setFieldPathSet(sfPaths, paths);
            tx.setFieldVL(sfSigningPubKey, alice.pk().slice());
            if (sig)
                tx.setFieldVL(sfTxnSignature, makeSlice(*sig));
            Serializer s;
            tx.add(s);
            Blob b(s.slice().data(), s.slice().data() + s.size());
            Blob const needle(20, zeroed);
            auto it =
                std::search(b.begin(), b.end(), needle.begin(), needle.end());
            if (BEAST_EXPECT(it != b.end()))
                std::fill(it, it + needle.size(), 0x00);
            return b;
        };

        Blob const unsignedBlob = build(nullptr);
        SerialIter sit(makeSlice(unsignedBlob));
        STTx parsed(sit);
        parsed.sign(alice.pk(), alice.sk());
        Blob const sig = parsed.getFieldVL(sfTxnSignature);
        Blob const blob = build(&sig);
        SerialIter sit2(makeSlice(blob));
        return {blob, STTx(sit2).getTransactionID()};
    }

    // Closing keeps working and advances the ledger.
    void
    closeAdvances(jtx::Env& env)
    {
        auto const seq = env.closed()->seq();
        env.close();
        BEAST_EXPECT(env.closed()->seq() == seq + 1);
    }

    static bool
    waitOpen(jtx::Env& env, uint256 const& id)
    {
        for (int i = 0; i < 200; ++i)
        {
            if (env.app().openLedger().current()->txExists(id))
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    void
    testVariant(Variant const& var, bool viaPeer)
    {
        testcase(
            std::string(viaPeer ? "peer: " : "submit tx_blob: ") + var.name);
        using namespace jtx;
        Env env(*this);
        auto const alice = jtx::Account{"alice"};
        auto const bob = jtx::Account{"bob"};
        env.fund(XRP(1000), alice, bob);
        env.close();

        auto const [blob, txid] = makeTx(env, var.paths, var.zeroed);

        if (viaPeer)
        {
            auto const peer = addFakePeer(env);
            deliver(*peer, blob);
            // A healthy control queued behind it: once applied, the poison
            // job has had its chance to run.
            auto const control = env.jt(pay(bob, alice, XRP(10)));
            Serializer s;
            control.stx->add(s);
            deliver(*peer, Blob(s.peekData().begin(), s.peekData().end()));
            BEAST_EXPECT(waitOpen(env, control.stx->getTransactionID()));
        }
        else
        {
            auto const r = env.rpc("submit", strHex(makeSlice(blob)));
            auto const& res = r[jss::result];
            BEAST_EXPECT(res[jss::error] != "internalSubmit");
            if (var.reject)
            {
                BEAST_EXPECT(res[jss::error] == "invalidTransaction");
                BEAST_EXPECT(
                    res[jss::error_exception] ==
                    std::string("fails local checks: ") + reason);
            }
            else
                BEAST_EXPECT(res[jss::engine_result] == "tecNO_DST");
        }

        if (var.reject)
        {
            BEAST_EXPECT(!env.app().openLedger().current()->txExists(txid));
            closeAdvances(env);
            BEAST_EXPECT(!env.closed()->txExists(txid));
            return;
        }
        BEAST_EXPECT(waitOpen(env, txid));
        closeAdvances(env);
        try
        {
            BEAST_EXPECT(env.closed()->txRead(txid).first != nullptr);
        }
        catch (std::exception const& ex)
        {
            fail(ex.what());
        }
    }

    // V7: sign-and-submit via JSON with a zero-account path step.
    void
    testJson()
    {
        testcase("V7 submit tx_json zero-account path step");
        using namespace jtx;
        Env env(*this);
        auto const alice = jtx::Account{"alice"};
        auto const carol = jtx::Account{"carol"};
        env.fund(XRP(1000), alice);
        env.close();

        Json::Value params;
        params[jss::secret] = "alice";
        Json::Value& tj = params[jss::tx_json];
        tj[jss::TransactionType] = "Payment";
        tj[jss::Account] = alice.human();
        tj[jss::Destination] = carol.human();
        tj[jss::Amount][jss::currency] = "USD";
        tj[jss::Amount][jss::issuer] = alice.human();
        tj[jss::Amount][jss::value] = "10";
        tj[jss::Paths][0u][0u][jss::account] = "rrrrrrrrrrrrrrrrrrrrrhoLvTp";

        auto const r = env.rpc("json", "submit", to_string(params));
        auto const& res = r[jss::result];
        BEAST_EXPECT(res[jss::error] == "invalidParams");
        BEAST_EXPECT(
            res[jss::error_message].asString().find(reason) !=
            std::string::npos);
        BEAST_EXPECT(env.app().getOPs().getLocalTxCount() == 0);
        closeAdvances(env);
    }

    // Parsed form of a poison blob: it re-serializes to canonical bytes
    // that no longer parse.
    std::shared_ptr<STTx const>
    makePoison(jtx::Env& env)
    {
        auto const v = variants().front();
        auto const [blob, txid] = makeTx(env, v.paths, v.zeroed);
        SerialIter sit(makeSlice(blob));
        return std::make_shared<STTx const>(sit);
    }

    static bool
    openContainsReadable(jtx::Env& env, uint256 const& id)
    {
        try
        {
            for (auto const& tx : env.app().openLedger().current()->txs)
                if (tx.first->getTransactionID() == id)
                    return true;
        }
        catch (std::exception const&)
        {
            return true;  // treat an unreadable ledger as a failure
        }
        return false;
    }

    // Guard: onClose / accept survive an unreadable entry in the open ledger.
    void
    testPoisonInOpenLedger()
    {
        testcase("open ledger holding an unreadable entry closes");
        using namespace jtx;
        Env env(*this);
        env.fund(XRP(1000), jtx::Account{"alice"});
        env.close();

        auto const poison = makePoison(env);
        auto const id = poison->getTransactionID();
        auto ser = std::make_shared<Serializer>();
        poison->add(*ser);
        env.app().openLedger().modify([&](OpenView& v, beast::Journal) {
            v.rawTxInsert(id, ser, nullptr);
            return true;
        });
        BEAST_EXPECT(env.app().openLedger().current()->txExists(id));

        closeAdvances(env);
        closeAdvances(env);
        BEAST_EXPECT(!env.closed()->txExists(id));
        BEAST_EXPECT(!env.app().openLedger().current()->txExists(id));
    }

    // Guard: NetworkOPs::submitTransaction does not throw.
    void
    testSubmitTransaction()
    {
        testcase("submitTransaction of an unreadable tx does not throw");
        using namespace jtx;
        Env env(*this);
        env.fund(XRP(1000), jtx::Account{"alice"});
        env.close();

        auto const poison = makePoison(env);
        try
        {
            env.app().getOPs().submitTransaction(poison);
            pass();
        }
        catch (std::exception const& ex)
        {
            fail(ex.what());
        }
        BEAST_EXPECT(!env.app().openLedger().current()->txExists(
            poison->getTransactionID()));
        closeAdvances(env);
    }

    // Guard: OpenLedger::apply_one drops retriable txs that fail local checks.
    void
    testAcceptRetries()
    {
        testcase("OpenLedger::accept drops an unreadable retriable tx");
        using namespace jtx;
        Env env(*this);
        env.fund(XRP(1000), jtx::Account{"alice"});
        env.close();

        auto const poison = makePoison(env);
        OrderedTxs retries({});
        retries.insert(poison);
        env.app().openLedger().accept(
            env.app(),
            env.current()->rules(),
            env.app().getLedgerMaster().getClosedLedger(),
            OrderedTxs({}),
            true,
            retries,
            tapNONE,
            "test");
        BEAST_EXPECT(
            !openContainsReadable(env, poison->getTransactionID()) &&
            !env.app().openLedger().current()->txExists(
                poison->getTransactionID()));
        closeAdvances(env);
    }

    // Guard: a cluster peer (local checks were skipped) cannot bypass the
    // round-trip check.
    void
    testCluster()
    {
        testcase("cluster peer cannot bypass the round-trip check");
        using namespace jtx;
        Env env(*this);
        auto const alice = jtx::Account{"alice"};
        auto const bob = jtx::Account{"bob"};
        env.fund(XRP(1000), alice, bob);
        env.close();

        auto const peer = addFakePeer(env);
        env.app().cluster().update(peer->getNodePublic(), "test", 256);
        BEAST_EXPECT(env.app().cluster().member(peer->getNodePublic()));
        BEAST_EXPECT(!env.app().getValidationPublicKey());
        auto const v = variants().front();
        auto const [blob, id] = makeTx(env, v.paths, v.zeroed);
        deliver(*peer, blob);
        auto const control = env.jt(pay(bob, alice, XRP(10)));
        Serializer s;
        control.stx->add(s);
        deliver(*peer, Blob(s.peekData().begin(), s.peekData().end()));
        BEAST_EXPECT(waitOpen(env, control.stx->getTransactionID()));
        // The jobs run concurrently, so give the poison one a chance too.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        BEAST_EXPECT(!env.app().openLedger().current()->txExists(id));
        closeAdvances(env);
        BEAST_EXPECT(!env.closed()->txExists(id));
    }

public:
    void
    run() override
    {
        for (auto const& v : variants())
        {
            testVariant(v, false);
            testVariant(v, true);
        }
        testJson();
        testPoisonInOpenLedger();
        testSubmitTransaction();
        testAcceptRetries();
        testCluster();
    }
};

BEAST_DEFINE_TESTSUITE(UnreadableTx, app, ripple);

}  // namespace test
}  // namespace ripple
