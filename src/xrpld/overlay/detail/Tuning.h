//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2012, 2013 Ripple Labs Inc.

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

#ifndef RIPPLE_OVERLAY_TUNING_H_INCLUDED
#define RIPPLE_OVERLAY_TUNING_H_INCLUDED

#include <xrpld/shamap/SHAMapInnerNode.h>

#include <xrpl/basics/ByteUtilities.h>

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace ripple {

namespace Tuning {

/**
 * How many ledgers off a server can be and we will
 * still consider it converged
 */
static constexpr std::uint32_t convergedLedgerLimit = 24;

/**
 * How many ledgers off a server has to be before we
 * consider it diverged
 */
static constexpr std::uint32_t divergedLedgerLimit = 128;

/**
 * The soft cap on the number of ledger entries in a single reply.
 */
static constexpr auto softMaxReplyNodes = 8192;

/**
 * The hard cap on the number of ledger entries in a single reply.
 */
static constexpr auto hardMaxReplyNodes = 12288;

/** The cap on the bytes of node data in a single reply. A reply stops taking
    nodes once it reaches this, so it exceeds it by at most one node. A
    TMGetObjectByHash reply also counts the index echoed with each object. */
static constexpr std::size_t softMaxReplyBytes{megabytes(8)};

/**
 * How many timer intervals a sendq has to stay large before we disconnect
 */
static constexpr auto sendqIntervals = 4;

/**
 * How many messages on a send queue before we refuse queries
 */
static constexpr auto dropSendQueue = 192;

/** How many bytes of messages on a send queue before we refuse queries. Replies
    vary widely in size, so `dropSendQueue` alone does not bound the memory they
    hold. This is room for eight full replies (`softMaxReplyBytes`). */
static constexpr std::size_t dropSendQueueBytes{megabytes(64)};

/**
 * How many messages we consider reasonable sustained on a send queue
 */
static constexpr auto targetSendQueue = 128;

/** How many bytes of reply a request is served before the reply is charged by
    its size. Typical replies are free, including one to the request an inbound
    ledger sends after each reply: up to 128 node IDs at depth 1. A relay pays
    the size charge for each TMGetLedger request it relays, and charges its
    origin the same when it passes the reply back. */
static constexpr std::size_t freeReplyBytes{megabytes(1)};

/** How many bytes of reply past `freeReplyBytes` cost one unit of charge. */
static constexpr std::size_t replyBytesPerUnit{kilobytes(4)};

/** The least a relayed TMGetLedger request is charged, in units: a tenth of
    the per-request charge it skips (feeModerateBurdenPeer, 250), since any
    peer can set the cookie. */
static constexpr std::size_t relayedRequestBaseUnits{25};

/** How many node IDs a relayed TMGetLedger request lists per unit of its
    minimum charge, on top of `relayedRequestBaseUnits`. */
static constexpr std::size_t relayedNodeIdsPerUnit{256};

/** The most balance requests relayed to one peer, and their replies, may build
    up at that peer, as its resource manager measures a balance. Each reply
    still to come counts as a full-size reply (`softMaxReplyBytes`) until it
    arrives. It is half the balance at which a peer is warned
    (Resource::warningThreshold, 5,000), so relaying, which sums the requests
    of all origins, keeps this node well below being disconnected by that peer.
    Past it, a request goes to another peer with the data, or is not relayed. A
    server drops the requests a peer relays to it past the same balance, rather
    than charging them, so a relay that keeps no such balance is not
    disconnected either. */
static constexpr std::int64_t maxRelayedBalance{2'500};

/** The most replies the requests one requester relayed through this node to
    one peer may be awaiting at once. Each awaited reply holds part of that
    peer's room under `maxRelayedBalance`, so without a share per requester,
    one requester could hold all of it and leave none for the others. */
static constexpr std::size_t maxRelayedRepliesPerRequester{10};

/**
 * How often to log send queue size
 */
static constexpr auto sendQueueLogFreq = 64;

/**
 * How often we check for idle peers (seconds)
 */
static constexpr auto checkIdlePeers = 4;

/**
 * The maximum number of levels to search
 */
static constexpr auto maxQueryDepth = 3;

/**
 * Size of buffer used to read from the socket.
 */
constexpr std::size_t kReadBufferBytes = 16384;

/**
 * TMGetObjectByHash differential pricing.
 *
 * Honest peers ask for at most 8 hashes per call (the header, or up to
 * 4 state + 4 tx hashes from `InboundLedger::getNeededHashes()`). The
 * free tier covers them at zero cost. Beyond that, each lookup is billed:
 * 'misses' cost much more than 'hits' because a miss does a node store seek
 * while a hit is usually served from cache. On top of that, a size-band
 * surcharge kicks in for larger requests, so a peer that keeps sending
 * them passes `Resource::dropThreshold` and gets disconnected.
 *
 * The resource manager compares the threshold (25000) with the decaying sum
 * of charges divided by `Resource::decayWindowSeconds` (32), so a peer is
 * dropped once charges made close together reach 800000. Counting the
 * feeModerateBurdenPeer (250) each request is charged on admission:
 *
 *   - Honest traffic (<= 8 objects per request) costs only the 250.
 *   - An all-miss request at `hardMaxReplyNodes` (12288) costs 99426, so
 *     the 9th in a burst drops the peer.
 *   - A 1024-object hit-only request costs 1358, so about 590 in a burst
 *     drop the peer.
 *
 * These costs do not depend on how large the objects are, so a reply is also
 * charged by its size (`PeerImp::computeReplyBytesFee`).
 */

/**
 * How many objects a request can ask for before per-lookup billing
 * begins?
 * Twice the honest peak (8) so a peer that occasionally retries a hash
 * never trips pricing. Same value as `SHAMapInnerNode::kBranchFactor`;
 * that's a coincidence, not a requirement.
 */
static constexpr auto kFreeObjectsPerRequest = 16;

/**
 * Cost of one cache-hit lookup. The unit; everything else is a
 * multiple of this.
 */
static constexpr auto kCostPerLookupHit = 1;

/**
 * Cost of one node-store miss, in units of `kCostPerLookupHit`.
 *
 * A miss does a node store disk seek; a hit usually comes from cache.
 * The 8x ratio is an order-of-magnitude guess at the latency gap on
 * SSD-backed nodes, not a measured number.
 */
static constexpr auto kCostPerLookupMiss = 8;

/**
 * Size-band surcharges. Whichever band a request's size falls into,
 * its surcharge is added once on top of the per-lookup cost.
 *
 * The job of the surcharge is to make crossing a band edge feel like
 * a step, not a slope. With these values, the cost roughly doubles or triples
 * at each cliff:
 *
 *     n=64: costs 48 => n=65 costs 149 (~3x jump)
 *     n=1024: costs 1108 => n=1025 costs 2009 (~2x jump)
 *
 * The 10x step between medium and large mirrors the ~16x step
 * between the band edges (64 -> 1024) so the cliff feels comparable
 * at both scales.
 */
static constexpr auto kCostBandSmall = 0;
static constexpr auto kCostBandMedium = 100;
static constexpr auto kCostBandLarge = 1000;

/**
 * How many hashes per type an honest peer asks for at a time.
 *
 * Matches the `4` passed to `neededStateHashes(4)` and
 * `neededTxHashes(4)` in `InboundLedger::getNeededHashes()`. Kept here
 * instead of imported from the ledger module so overlay stays
 * self-contained; if that `4` ever changes, update this in lockstep or
 * the band thresholds below will start charging honest peers.
 */
static constexpr auto kLegitHashesPerType = 4;

/**
 * Cutoffs that decide which size band a request falls into.
 *
 * A SHAMap inner node has 16 children; an honest peer asks for 4
 * hashes per type. So:
 *
 *   kBandSmallMax  = 4 * 16    =   64  // one inner node's worth
 *   kBandMediumMax = 4 * 16^2  = 1024  // a depth-2 subtree's worth
 *
 * A request up to 64 objects is small (no surcharge); up to 1024 is
 * medium; anything larger is large. The bounds are inclusive: a
 * request of exactly 64 is small, 65 is medium. Anything past 1024 is
 * well beyond what the honest sync path produces, so it's billed at
 * the large rate to drive attack-shaped traffic over the drop
 * threshold quickly.
 */
static constexpr auto kBandSmallMax =
    kLegitHashesPerType * SHAMapInnerNode::branchFactor;
static constexpr auto kBandMediumMax =
    kBandSmallMax * SHAMapInnerNode::branchFactor;

}  // namespace Tuning

}  // namespace ripple

#endif
