//
// PoolDatabase - sqlite wrapper for the pool server's persistent state.
//
// Stores the set of registered nodes (peerId -> payout address), the
// canonical permanent-assets list (one row per assetId/txhash/cid with a
// page number), the payouts ledger, and pool config. Uses the sqlite3
// amalgamation already in src/sqlite3.c.
//

#ifndef DIGIASSET_POOL_DATABASE_H
#define DIGIASSET_POOL_DATABASE_H

#include "sqlite3.h"
#include "PeerIdent.h"
#include "StoragePlan.h"
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// Thread-safe sqlite wrapper holding all durable pool-server state: the
// registered-node table (payout address, first/last seen, dial-back
// verification counters, last observed IP), the permanent-assets list and its
// per-page done/daily metadata, the payouts ledger, and a key/value runtime
// config store. Every public method takes an internal mutex, so it is safe to
// call from the HTTP worker threads, the verifier thread, and the dashboard
// thread concurrently. Builds/migrates its schema on construction.
class PoolDatabase {
public:
    explicit PoolDatabase(const std::string& dbPath);
    ~PoolDatabase();

    PoolDatabase(const PoolDatabase&) = delete;
    PoolDatabase& operator=(const PoolDatabase&) = delete;

    // Node registration. Called on keepalive and /list requests.
    // First call inserts; subsequent calls update lastSeen and payoutAddress.
    // observedIp is the node's public IP as seen at registration (used to
    // geolocate it for the world map); a blank observedIp leaves any
    // previously stored address untouched.
    // A node's `secret` is bound on first registration. A later registration for
    // the same peerId may only change payoutAddress if it presents the matching
    // secret - this stops a payout-address takeover by re-POSTing a victim's
    // peerId (audit M1). A mismatched secret is rejected entirely.
    // A NEW row is also refused when its libp2p id (the /p2p/<id> at the end)
    // already belongs to another secret: the oldest row for an id owns it, so a
    // stranger can't register someone else's node under a new address.
    // allowNew=false refuses new rows outright (the server's registration limit)
    // while still updating existing ones.
    enum class Upsert { Inserted, Updated, Rejected, Limited };
    Upsert upsertNode(const std::string& peerId,
                      const std::string& payoutAddress,
                      const std::string& secret = "",
                      const std::string& observedIp = "",
                      bool allowNew = true);
    // Is there a row for exactly this peerId?
    bool nodeExists(const std::string& peerId);

    // Dial-back verification state. The PoolVerifier thread calls these
    // after each probe attempt.
    //   recordVerifySuccess: bumps lastVerifyOk, resets verifyFails to 0
    //   recordVerifyFailure: increments verifyFails (lastVerifyOk unchanged)
    void recordVerifySuccess(const std::string& peerId);
    void recordVerifyFailure(const std::string& peerId);

    // Returns up to `limit` peerIds the verifier should probe next,
    // ordered by lastVerifyOk ascending (least-recently-verified first).
    // Used by PoolVerifier to pick work each iteration.
    std::vector<std::string> getPeerIdsForVerification(unsigned int limit);

    // Counts for the dashboard Verified: row.
    unsigned int countVerifiedSince(int64_t unixSeconds);
    unsigned int countFailedOut(); // nodes with verifyFails >= 3

    // Permanent assets (one row per (assetId, txHash, cid) tuple).
    // Used by the first-run snapshot and, later, operator-added entries.
    void insertPermanentAsset(const std::string& assetId,
                              const std::string& txHash,
                              const std::string& cid,
                              unsigned int page);

    // Remove permanent rows by CID. Returns how many rows went.
    //
    // Needed because /permanent/add is INSERT OR IGNORE with no inverse, so a
    // bad entry was permanent in the literal sense. A marketplace published
    // "ipfs://<cid>" strings instead of bare CIDs for a while (its asset reader
    // returns the media reference as a URI, and nothing collapsed it), which
    // left rows no node can pin: the fetcher asks IPFS for a CID that is not a
    // CID and moves on. Inert, but they sit in every page body forever and make
    // the list look wrong to anyone reading it.
    unsigned int removePermanentCids(const std::vector<std::string>& cids);

    // Remove every permanent row whose cid cannot be a CID, meaning it contains
    // a character no CID has.
    //
    // The predicate is deliberately narrow: a CID is base58btc or base32, so
    // alphanumeric throughout. Anything holding a ':' or a '/' is a URI or a
    // path, not a CID. That catches the "ipfs://..." rows and the
    // "ipfs://<cid>/file.png" ones without being able to touch a real entry.
    //
    // Returns how many rows went.
    unsigned int removeMalformedPermanentCids();

    // Mark a permanent page as done=true. The snapshot sets this based on
    // whether mctrivia's source page had done=true at fetch time.
    void setPermanentPageDone(unsigned int page, bool done, const std::string& daily);

    // Pick the page an operator/marketplace-added asset should be written to.
    // Returns the highest page that is NOT yet marked done, so clients (which
    // walk pages upward and park on the first non-done page, re-fetching it
    // each cycle) pick up new additions without a restart. Rolls to a fresh
    // page — marking the current one done — once it fills, to keep page bodies
    // a sane size. On an empty pool it returns the stock client start page (23)
    // so a default client's walk actually reaches these entries.
    unsigned int getWritablePage();

    // Has the first-run snapshot already populated the db?
    bool hasPermanentData();

    // Every permanent asset (assetId, txHash, cid). Used to answer a peer pool's
    // GET /peer/assets so it can mirror our list into its own (INSERT OR IGNORE).
    struct PermanentAssetRow {
        std::string assetId;
        std::string txHash;
        std::string cid;
    };
    std::vector<PermanentAssetRow> getAllPermanentAssets();

    // Return up to `limit` random CIDs from the permanent list. Used by the
    // verifier's NAT-tolerant fallback: it runs findprovs on these to see
    // whether a NAT'd node has announced itself as a provider of content it
    // is supposed to be pinning.
    std::vector<std::string> getSampleCids(unsigned int limit);

    // Build the JSON body for /permanent/<page>.json: the {changes, daily, done}
    // shape mctrivia's server uses, serialized as a string the HTTP handler
    // can send straight to the client.
    std::string buildPermanentPageJson(unsigned int page);

    // Build the JSON body for /nodes.json - array of {id: peerId} objects
    // for every node seen within the last 7 days.
    std::string buildNodesJson();

    // Build the JSON body for /map.json - for now, one empty-geo entry per
    // known node so the existing dashboard's node count isn't wrong.
    std::string buildMapJson();

    // Dashboard counters.
    unsigned int countNodesSeenSince(int64_t unixSeconds);
    unsigned int countTotalNodes();
    unsigned int countActiveNodes();   // seen in last 7d AND verifyFails < 3 (matches /nodes.json + map)
    unsigned int countPermanentAssets();
    unsigned int countPermanentPages();

    // Phase 3: payout support.
    // Returns (peerId, payoutAddress) pairs for nodes eligible for payout:
    // lastVerifyOk within last 24h AND verifyFails < 3 AND lastSeen within 7 days.
    struct PayoutTarget {
        std::string peerId;
        std::string payoutAddress;
        double coverage    = 0.0;   // 0..1 EMA: share of sampled CIDs this node provides
        double reliability = 0.0;   // 0..1 EMA: share of verify rounds it passed
        double weight      = 0.0;   // the payout weight (see StoragePlan.h)
        int64_t assignedBytes = 0;  // bytes the plan assigns this node to hold
        unsigned int assignedCids = 0;
        double held        = 0.0;   // 0..1 proof score, or legacy coverage estimate
        bool legacy        = false; // never answered a storage challenge
    };
    // The paid set and its weights under the storage plan: a capped number of
    // paid nodes, `replicas` paid copies of each file, weighted by bytes held.
    std::vector<PayoutTarget> getVerifiedPayoutTargets(const StoragePlan::Config& plan = StoragePlan::Config());

    // Storage plan inputs. Eligible nodes (seen 7d, verified 24h, fewer than 3
    // consecutive failures) with their scores, and every distinct CID with its
    // measured size (0 = not measured yet). One node per libp2p identity: the
    // owner's most recently seen row, carrying the best scores of the owner's
    // eligible rows, so an IP change neither pays twice nor resets the node's
    // standing (see PeerIdent::payableRows).
    std::vector<StoragePlan::Node> getPlanNodes();
    std::vector<StoragePlan::Cid> getPlanCids();
    std::vector<std::string> getCidsMissingSize(unsigned int limit);
    void setCidSize(const std::string& cid, int64_t sizeBytes);

    // Storage challenges: "send the SHA-256 of bytes [offset, offset+length)
    // of this CID". Issued on keepalive, answered on POST /proof.
    struct Challenge {
        std::string id;
        std::string peerId;
        std::string cid;
        int64_t offset = 0;
        int64_t length = 0;
        int64_t issuedAt = 0;
    };
    // Does this secret match the one bound to peerId? An unbound (empty)
    // secret never matches: a proof must come from the node that registered.
    bool nodeSecretMatches(const std::string& peerId, const std::string& secret);
    // The node's unanswered challenge still inside its deadline, if any.
    bool getOpenChallenge(const std::string& peerId, Challenge& out);
    void insertChallenge(const Challenge& c);
    // Claim an open challenge for answering: marks it answered (so it can be
    // answered once) and returns it. False if unknown, someone else's,
    // already answered, or past its deadline.
    bool claimChallenge(const std::string& id, const std::string& peerId, Challenge& out);
    // Record a claimed challenge's verdict and fold it into the node's proof
    // score. Every verdict counts toward proofAnswered.
    void recordProofResult(const std::string& id, const std::string& peerId, bool passed);
    // Close challenges past their deadline. A node that has answered before is
    // scored a fail for one it ignored; a node on an older client that has
    // never answered is not penalised (StoragePlan's legacyFactor covers it).
    unsigned int expireChallenges();

    // Fairness scoring: fold one verify round's observation into a node's
    // coverage + reliability EMAs. coverageObs is that round's hit-rate (0..1),
    // applied only if hasCoverageSample (skip on a measurement gap so it doesn't
    // penalize the node); verifyOk is whether it passed reachability this round.
    void updateNodeScores(const std::string& peerId, double coverageObs, bool hasCoverageSample, bool verifyOk);

    // Record a completed payout in the ledger.
    // Record a payout whose send RESULT was ambiguous (RPC timeout after the tx
    // may have broadcast): a pending ledger row (paidTxid NULL) that advances the
    // once-per-period guard so a re-run can't blindly double-pay. (audit M7)
    void recordPendingPayout(const std::string& payoutAddress, int64_t amountDgbSat);
    void recordPayout(const std::string& payoutAddress, int64_t amountDgbSat,
                      const std::string& txid);

    // Durable once-per-period guard around a payout broadcast. beginPayoutPeriod()
    // writes a sentinel ledger row (advancing getLastPayoutAt) and returns its id
    // BEFORE the send, so a tx that broadcasts but fails to record can't be
    // re-run into a double-pay. abortPayoutPeriod(id) removes it iff the send
    // cleanly failed (nothing left the wallet). (B-POOL4)
    int64_t beginPayoutPeriod();
    void abortPayoutPeriod(int64_t guardId);

    // Ledger totals for dashboard display.
    double getPaidTotalDgb();        // sum of all paid-out DGB
    unsigned int getPaidCount();     // number of payout transactions

    // Unix time of the most recent successful payout (0 if none). Used to
    // enforce the once-per-period spend guard so pressing [E] twice in quick
    // succession can't double-pay.
    int64_t getLastPayoutAt();

    // Recent payouts for the public ledger on the pool web page. Newest first.
    struct PayoutRow {
        std::string payoutAddress;
        int64_t amountDgbSat = 0;
        int64_t paidAt = 0;
        std::string txid;
    };
    std::vector<PayoutRow> getRecentPayouts(unsigned int limit);

    // Observed public IP for every node seen since the given unix time (skips
    // rows with no recorded address). Used to geolocate nodes for the world map
    // on the pool web page. The IP is captured from the node's registration
    // connection, not derived from its peerId.
    std::vector<std::string> getActiveNodeIps(int64_t sinceUnix);

    // Pool-local config key/value store (separate from the operator's
    // editable pool.cfg; this is runtime state like "last snapshot time").
    void setConfig(const std::string& key, const std::string& value);
    std::string getConfig(const std::string& key, const std::string& defaultValue = "");

    // ---- Identity proof (POST /identity) ----
    // Has this libp2p id been proven by a node presenting this secret?
    bool identityProven(const std::string& id, const std::string& secret);
    // A node proved (by signing the pool's nonce with its IPFS key) that it IS
    // this libp2p id. Its exact row is created or taken over with `secret` and
    // `payoutAddress`, and every other row of the id held by `secret` or by
    // `oldSecret` (the secret it is moving away from) moves to `secret`. Rows
    // other secrets made for the id stay, but no longer own it, so are not paid.
    void claimIdentity(const std::string& peerId, const std::string& payoutAddress,
                       const std::string& secret, const std::string& oldSecret,
                       const std::string& observedIp);
    // Payouts require a proven identity, except for nodes registered before the
    // pool first required it, which get PeerIdent::ProofRule::GRACE_SECONDS to
    // update. The first call records that start date in pool_config.
    void setRequireIdentity(bool require);
    int64_t identitySince() const { return _proof.since; }
    unsigned int countProvenIdentities();

private:
    sqlite3* _db = nullptr;
    std::mutex _mutex;
    PeerIdent::ProofRule _proof;
    void exec(const char* sql);
    void buildSchema();
};

#endif // DIGIASSET_POOL_DATABASE_H
