/*__________________________________________________________________________________________

			Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

			(c) Copyright The Nexus Developers 2014 - 2026

			Distributed under the MIT software license, see the accompanying
			file COPYING or http://www.opensource.org/licenses/mit-license.php.

			"ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#pragma once
#ifndef NEXUS_TAO_LEDGER_TYPES_MEMPOOL_H
#define NEXUS_TAO_LEDGER_TYPES_MEMPOOL_H

#include <LLC/types/uint1024.h>

#include <TAO/Register/include/enum.h>

#include <TAO/Ledger/types/transaction.h>
#include <TAO/Ledger/types/state.h>
#include <Legacy/types/transaction.h>

#include <Legacy/types/outpoint.h>

#include <Util/include/mutex.h>

#include <memory>

namespace LLP
{
    class TritiumNode;
}

/* Global TAO namespace. */
namespace TAO
{

    /* Ledger Layer namespace. */
    namespace Ledger
    {

        /** Maximum number of unique conflicted ROOT transaction hashes
         *  tracked in Mempool::mapConflicts before the entire conflict DAG is
         *  cleared to bound memory use. Under normal operation mapConflicts is
         *  pruned by Mempool::Check()'s reconciliation pass (see
         *  CONFLICTS_SWEEP_INTERVAL_SECONDS below for why that pass must not
         *  depend solely on new blocks connecting), but while the chain tip is
         *  stalled that pass runs rarely, allowing peers to relay an unbounded
         *  number of distinct conflicting transactions into this map. This is
         *  the same intentional cheap DoS guard already used for
         *  mapLastMissing/mapCheckRejects: clearing all entries at once is O(n)
         *  but avoids the complexity of LRU eviction, and any conflict wiped
         *  here that is still relevant will simply be re-added the next time
         *  the transaction is relayed/requested.
         *  10000 matches the existing MAX_MISSING_MAP_ENTRIES threshold
         *  used for mapLastMissing (see TAO/Ledger/include/process.h):
         *  it is chosen for consistency with that already-established
         *  cap rather than a distinct measurement, since both maps hold
         *  comparably small, transient, hash-keyed entries and are
         *  bounded for the same "cheap DoS guard" reason.
         *
         *  Option C: mapConflicts is ROOT-ONLY. Descendants of a conflicted
         *  root are parked in the dependent index (see MAX_CONFLICT_DEPENDENTS)
         *  rather than cascaded into mapConflicts. **/
        static const uint32_t MAX_CONFLICTS_MAP_ENTRIES = 10000;


        /** Maximum number of parked conflict DEPENDENTS (sigchain tails hanging
         *  off a conflict root). Mirrors MAX_CONFLICTS_MAP_ENTRIES. Dependents
         *  are soft-parked without ERROR/relay amplification; when the root
         *  resolves or is evicted the dependent tree is re-evaluated or dropped.
         *  Bounding prevents a long peer-offered tail from unbounded RAM growth
         *  while a few sticky roots sit unresolved (the "mempool RAM error"
         *  class that a restart used to clear). **/
        static const uint32_t MAX_CONFLICT_DEPENDENTS = 10000;


        /** Maximum number of consecutive DEFERRED_LOCAL_STATE passes that
         *  Check() will retain a genesis's transactions in mapConflicts before
         *  force-evicting them.  An ancestor-on-main-chain conflict that has
         *  not resolved after this many sweeps is genuinely unresolvable (or
         *  a sign of a larger chain problem) and should stop consuming cycles.
         *
         *  Sized relative to CONFLICTS_SWEEP_INTERVAL_SECONDS (30 s): 20
         *  retries × 30 s = 10 minutes of retention — enough for the node to
         *  catch up in any reasonable network scenario before giving up. **/
        static const uint32_t MAX_CONFLICT_STALE_RETRIES = 20;


        /** Maximum number of newly queued UNKNOWN-ancestor requests before
         *  Check() force-evicts a genesis's transactions from mapConflicts.
         *  UNKNOWN means the conflicting predecessor's
         *  block could not be located on disk at all -- distinct from
         *  DEFERRED_LOCAL_STATE (ancestor confirmed on our main chain) and
         *  INVALID_ABSOLUTE (ancestor confirmed off our main chain).  This
         *  most commonly happens while a node is still catching up to a
         *  peer's canonical branch after being wedged on a stale/orphaned
         *  side branch, so it needs a larger budget than
         *  MAX_CONFLICT_STALE_RETRIES: resolving it depends on a full block
         *  sync completing (which can take longer than a single idle
         *  sigchain reconnecting), not just local state catching up.
         *
         *  At the usual CONFLICTS_SWEEP_INTERVAL_SECONDS (30 s) cadence, 80
         *  successful retries represent about 40 minutes of retention. **/
        static const uint32_t MAX_UNKNOWN_ANCESTOR_RETRIES = 80;


        /** Minimum number of seconds between periodic,
         *  chain-tip-independent calls to Mempool::Check() from
         *  TritiumNode's per-connection GENERIC event handler. Check()'s
         *  conflict-reconciliation/eviction pass previously only ran after a
         *  block successfully connected to the best chain, so while the tip is
         *  stalled (e.g. a stuck fork or a weak-network dry spell with no mined
         *  blocks), mapConflicts was never pruned or re-tested against disk.
         *  This periodic sweep is a global cooldown (guarded by a single shared
         *  timestamp, not per-connection) so it fires on a fixed cadence
         *  regardless of how many peers are connected. **/
        static const uint64_t CONFLICTS_SWEEP_INTERVAL_SECONDS = 30;
        /** [C1] Read-only result of computing how far the best chain has
         *  diverged from a genesis's on-disk expected predecessor
         *  transaction. Populated by Mempool::ComputeForkDivergence(), which
         *  performs no rollback and has no side effects (no cooldown, no
         *  counter mutation), so it is safe to call at any time -- including
         *  from a diagnostic RPC -- to answer "how deep would an
         *  -revertblocks=N need to be right now for this genesis?" without
         *  guessing. **/
        struct ForkDivergenceInfo
        {
            /** True if disk's committed hashLast for the genesis already
             *  matches hashPrevTx, i.e. there is no divergence to report. **/
            bool fResolved = false;

            /** True if the block hosting hashPrevTx could be located on disk. **/
            bool fAncestorFound = false;

            /** True if that ancestor block is part of our current best chain. **/
            bool fAncestorOnMainChain = false;

            /** Disk-committed last transaction hash for the genesis. **/
            uint512_t hashOurLast = 0;

            /** The predecessor transaction hash the conflicting/canonical
             *  transaction expects (input to the computation). **/
            uint512_t hashPrevTx = 0;

            /** Hash of the block that committed hashPrevTx, if found. **/
            uint1024_t hashAncestorBlock = 0;

            /** Full block state of the ancestor block, if found. **/
            TAO::Ledger::BlockState stateAncestor;

            /** Height of the ancestor block, if found. **/
            uint32_t nAncestorHeight = 0;

            /** Current best chain height at the time of computation. **/
            uint32_t nBestHeight = 0;

            /** Number of blocks a rollback to the ancestor would disconnect.
             *  Only meaningful when fAncestorFound && fAncestorOnMainChain. **/
            uint32_t nDepth = 0;

            /** Human-readable reason computation could not fully complete
             *  (empty if fResolved or a valid depth/ancestor was computed). **/
            std::string strError;
        };


        /** Mempool
         *
         *  The memory pool class where transactions are stored until they are validated
         *  and added to the ledger.
         *
         **/
        class Mempool
        {
        public:

            /* Mutex to local access to the mempool */
            mutable std::recursive_mutex MUTEX;

        private:

            /** The transactions in the ledger memory pool. **/
            std::map<uint512_t, Legacy::Transaction> mapLegacy;


            /** The transactions in conflicted legacy memory pool. */
            std::map<uint512_t, Legacy::Transaction> mapLegacyConflicts;


            /** The transactions in the ledger memory pool. **/
            std::map<uint512_t, TAO::Ledger::Transaction> mapLedger;


            /** Conflict ROOTS only (Option C). A root is a transaction that
             *  directly disagrees with the live tip (CLAIMED prev, hashPrevTx
             *  != disk/mempool last, or duplicate genesis). Descendants of a
             *  root are NOT stored here — they park in the dependent index. **/
            std::map<uint512_t, TAO::Ledger::Transaction> mapConflicts;


            /** Per-genesis index of the earliest (lowest nSequence) conflict
             *  root currently in mapConflicts. Gives O(1) "does this genesis
             *  have a conflict tip?" and feeds Check()/ComputeForkDivergence
             *  without a full mapConflicts scan. **/
            std::map<uint256_t, uint512_t> mapConflictRootByGenesis;


            /** Conflict DEPENDENTS keyed by hashPrevTx (parent). Mirrors the
             *  orphan queue shape: at most one parked child per parent slot.
             *  Children of roots (and of other dependents) land here instead of
             *  cascading into mapConflicts. No ERROR log, no NOTIFY relay. **/
            std::map<uint512_t, TAO::Ledger::Transaction> mapConflictDependents;


            /** Conflict DEPENDENTS keyed by their own tx hash, for Has()/Get()
             *  and for "is my prev a parked dependent?" checks in Accept(). **/
            std::map<uint512_t, TAO::Ledger::Transaction> mapConflictDependentsByIndex;


            /** Nesting depth of ProcessConflictDependents. Accept()'s terminal
             *  dependent drain is skipped while this is non-zero so the outer
             *  while-loop owns forward progress (O(1) stack for long tails). **/
            uint32_t nConflictDepDrainDepth;


            /** Per-genesis count of consecutive DEFERRED_LOCAL_STATE passes in
             *  Check()'s conflict-reconciliation loop.  When the count exceeds
             *  MAX_CONFLICT_STALE_RETRIES the genesis's transactions are
             *  force-evicted from mapConflicts so they stop consuming sweep
             *  cycles.  Bounded to MAX_CONFLICTS_MAP_ENTRIES entries; cleared
             *  wholesale when the cap is hit, matching the mapConflicts pattern. **/
            std::map<uint256_t, uint32_t> mapConflictRetries;


            /** Genesis-ids for which a STRANDED_STATE_DETECTED warning has
             *  already been emitted during the current session.  Bounded to
             *  MAX_CONFLICTS_MAP_ENTRIES entries; wholesale-cleared when full.
             *  Guards the "once per genesis" requirement for the operator
             *  diagnostic so the logs are actionable rather than noisy. **/
            std::set<uint256_t> setStrandedGeneses;


            /** Per-genesis count of newly queued UNKNOWN-ancestor GETs (the
             *  conflicting predecessor's block is not on disk at all) in
             *  Check()'s conflict-reconciliation loop.  Tracked separately
             *  from mapConflictRetries because UNKNOWN is a distinct
             *  classification from DEFERRED_LOCAL_STATE with its own, larger
             *  retry budget (MAX_UNKNOWN_ANCESTOR_RETRIES).  Bounded to
             *  MAX_CONFLICTS_MAP_ENTRIES entries; cleared wholesale when the
             *  cap is hit, matching the mapConflictRetries pattern. **/
            std::map<uint256_t, uint32_t> mapUnknownAncestorRetries;

            /** Start the next conflict sweep after the last successfully requested genesis. **/
            uint256_t hashLastUnknownAncestorRequest{0};


            /** Genesis-ids for which an UNKNOWN-ancestor STRANDED_STATE
             *  diagnostic has already been emitted during the current
             *  session.  Bounded to MAX_CONFLICTS_MAP_ENTRIES entries;
             *  wholesale-cleared when full.  Guards the "once per genesis"
             *  requirement so the logs stay actionable rather than noisy. **/
            std::set<uint256_t> setUnknownAncestorGeneses;


            /** Bounds the whole conflict DAG (roots + dependents + per-genesis
             *  indexes) before inserting a new root or dependent. When either
             *  cap is hit the entire DAG is cleared (cheap DoS guard). **/
            void BoundConflictDAG();


            /** Insert tx as a conflict ROOT. Updates mapConflictRootByGenesis
             *  to track the earliest sequence root per genesis. No-op if the
             *  hash is already a root. **/
            void AddConflictRoot(const TAO::Ledger::Transaction& tx);


            /** Erase a single conflict root by hash and repair the per-genesis
             *  index (re-scan remaining roots for that genesis, or drop the
             *  index entry). Does not touch dependents — caller decides. **/
            void EraseConflictRoot(const uint512_t& hashTx);


            /** Drop a conflict root and its entire parked dependent chain
             *  (walk mapConflictDependents by successive hashes). Also repairs
             *  mapConflictRootByGenesis. **/
            void DropConflictTree(const uint512_t& hashRoot);


            /** Drop the parked dependent chain hanging off hashParent (children
              *  and further tail only — does not erase hashParent itself from
              *  roots or dependent indexes). Preserves the DAG invariant that
              *  every dependent is reachable from a live parent slot. **/
            void DropConflictDependents(const uint512_t& hashParent);


            /** Soft-park a descendant of a conflicted/dependent parent.
              *  Returns true if parked (or already parked). Never ERROR-logs
              *  and never relays. Refuses to park when BoundConflictDAG wiped
              *  the parent, so dependents cannot sit detached from any root. **/
            bool ParkConflictDependent(const TAO::Ledger::Transaction& tx);


            /** True when hashTx is a conflict root OR a parked dependent. **/
            bool IsConflictNode(const uint512_t& hashTx) const;


            /** After a root resolves (disk tip matches) or is cleared as stale
             *  because the prev confirmed on disk, walk parked dependents and
             *  re-run Accept() in chain order — same shape as ProcessOrphans.
             *  The walk is iterative; Accept() must not recurse back into this
             *  drain while it is active (see nConflictDepDrainDepth). **/
            void ProcessConflictDependents(const uint512_t& hashParent);


            /** Clear DEFERRED/UNKNOWN retry + once-per-genesis diagnostic state
             *  for hashGenesis (used on resolve and eviction). **/
            void ClearGenesisConflictState(const uint256_t& hashGenesis);


            /** Oprhan transactions in queue. **/
            std::map<uint512_t, TAO::Ledger::Transaction> mapOrphans;

            /** Missing predecessors whose GET could not be queued. **/
            std::set<uint512_t> setOrphanRequestsToRetry;


            /** MAp of orphan transactions so we can retrieve from memory if we have. **/
            std::map<uint512_t, TAO::Ledger::Transaction> mapOrphansByIndex;


            /** Track how many times we ask for an ORPHAN to limit retries. **/
            std::map<uint512_t, uint64_t> mapRequestCount;


            /** Record of conflicted transactions in mempool. **/
            std::map<uint512_t, uint512_t> mapClaimed;


            /** Record of conflicted transactions in mempool. **/
            std::set<uint512_t> mapRejected;


            /** Record of legacy inputs in the mempool. **/
            std::map<Legacy::OutPoint, uint512_t> mapInputs;


            /** Set to keep track of duplicate orphans by index. **/
            std::set<uint512_t> setOrphansByIndex;


        public:

            /** Default Constructor. **/
            Mempool();


            /** Default Destructor. **/
            ~Mempool();


            /** AddUnchecked.
             *
             *  Add a transaction to the memory pool without validation checks.
             *
             *  @param[in] tx The transaction to add.
             *
             *  @return true if added.
             *
             **/
            bool AddUnchecked(const TAO::Ledger::Transaction& tx);


            /** AddUnchecked
             *
             *  Add a legacy transaction to the memory pool without validation checks.
             *
             *  @param[in] tx The transaction to add.
             *
             *  @return true if added.
             *
             **/
            bool AddUnchecked(const Legacy::Transaction& tx);


            /** Accept
             *
             *  Accepts a transaction with validation rules.
             *
             *  @param[in] tx The transaction to add.
             *  @param[in] pnode The node that transaction is accepted from.
             *
             *  @return true if added.
             *
             **/
            bool Accept(const TAO::Ledger::Transaction& tx, LLP::TritiumNode* pnode = nullptr);


            /** Accept
             *
             *  Accepts a legacy transaction with validation rules.
             *
             *  @param[in] tx The transaction to add.
             *
             *  @return true if added.
             *
             **/
            bool Accept(const Legacy::Transaction& tx, LLP::TritiumNode* pnode = nullptr);


            /** ProcessOrphans
             *
             *  Process orphan transactions if triggered in queue.
             *
             *  @param[in] hash The hash of spent output
             *
             *  @return true if spent.
             *
             **/
            void ProcessOrphans(const uint512_t& hash);

            /** Retry failed predecessor GETs on a connected peer. **/
            void RetryOrphanRequests(LLP::TritiumNode& peer);


            /** IsSpent
             *
             *  Checks if a given output is spent in memory.
             *
             *  @param[in] hash The hash of spent output
             *  @param[in] n The output number being checked
             *
             *  @return true if spent.
             *
             **/
            bool IsSpent(const uint512_t& hash, const uint32_t n);


            /** Get
             *
             *  Gets a transaction from mempool including conflicted memory.
             *
             *  @param[in] hashTx Hash of transaction to get.
             *
             *  @param[out] tx The retrieved transaction
             *  @param[out] fConflicted Flag to determine if transaction is conflicted
             *
             *  @return true if pool contained transaction.
             *
             **/
            bool Get(const uint512_t& hashTx, TAO::Ledger::Transaction &tx, bool &fConflicted) const;


            /** Get
             *
             *  Gets a transaction from mempool
             *
             *  @param[in] hashTx Hash of transaction to get.
             *
             *  @param[out] tx The retrieved transaction
             *
             *  @return true if pool contained transaction.
             *
             **/
            bool Get(const uint512_t& hashTx, TAO::Ledger::Transaction &tx) const;


            /** Get
             *
             *  Gets a transaction by genesis.
             *
             *  @param[in] hashTx Hash of transaction to get.
             *
             *  @param[out] vTx The list of retrieved transaction
             *
             *  @return true if pool contained transaction.
             *
             **/
            bool Get(const uint256_t& hashGenesis, std::vector<TAO::Ledger::Transaction> &vTx) const;


            /** Get
             *
             *  Gets a transaction by genesis.
             *
             *  @param[in] hashTx Hash of transaction to get.
             *
             *  @param[out] tx The last tx by genesistransaction
             *
             *  @return true if pool contained transaction.
             *
             **/
            bool Get(const uint256_t& hashGenesis, TAO::Ledger::Transaction &tx) const;


            /** Get
             *
             *  Gets a legacy transaction from mempool
             *
             *  @param[in] hashTx Hash of legacy transaction to get.
             *
             *  @param[out] tx The retrieved legacy transaction
             *  @param[out] fConflicted Flag to determine if transaction is conflicted
             *
             *  @return true if pool contained legacy transaction.
             *
             **/
            bool Get(const uint512_t& hashTx, Legacy::Transaction &tx, bool &fConflicted) const;


            /** Get
             *
             *  Gets a legacy transaction from mempool
             *
             *  @param[in] hashTx Hash of legacy transaction to get.
             *
             *  @param[out] tx The retrieved legacy transaction
             *
             *  @return true if pool contained legacy transaction.
             *
             **/
            bool Get(const uint512_t& hashTx, Legacy::Transaction &tx) const;


            /** Has
             *
             *  Checks if a transaction exists.
             *
             *  @param[in] hashTx Hash of transaction to check.
             *
             *  @return true if transaction in mempool.
             *
             **/
            bool Has(const uint512_t& hashTx) const;


            /** InPool
             *
             *  Checks if a transaction is in the live ledger pool.
             *  Unlike Has(), this is false for orphans, conflict roots, and
             *  parked conflict dependents.
             *
             *  @param[in] hashTx Hash of transaction to check.
             *
             *  @return true if transaction is in mapLedger.
             *
             **/
            bool InPool(const uint512_t& hashTx) const;


            /** ClaimedDescendants
             *
             *  Live ledger-pool transactions that claim hashParent, nearest
             *  child first. Walks mapClaimed so a just-admitted orphan tail is
             *  visible even when a genesis-wide sequence walk would truncate.
             *
             *  @param[in] hashParent Parent transaction hash.
             *  @param[out] vtx Descendants, nearest first. Cleared on entry.
             *
             **/
            void ClaimedDescendants(const uint512_t& hashParent, std::vector<TAO::Ledger::Transaction>& vtx) const;


            /** Has
             *
             *  Checks if a genesis exists.
             *
             *  @param[in] hashGenesis Hash of genesis to check.
             *
             *  @return true if transaction in mempool.
             *
             **/
            bool Has(const uint256_t& hashGenesis) const;


            /** Remove
             *
             *  Remove a transaction from pool.
             *
             *  @param[in] hashTx Hash of transaction to remove.
             *
             *  @return true if removed.
             *
             **/
            bool Remove(const uint512_t& hashTx);


            /** Check
             *
             *  Check the memory pool for consistency.
             *
             *  @param[in] requestPeer Optional peer for predecessor GETs; defaults to a random connection.
             *
             **/
            void Check(const std::shared_ptr<LLP::TritiumNode>& requestPeer = {});


            /** List
             *
             *  List transactions in memory pool.
             *
             *  @param[out] vHashes List of transaction hashes.
             *  @param[in] nCount The total transactions to get.
             *
             *  @return true if list is not empty.
             *
             **/
            bool List(std::vector<uint512_t> &vHashes, uint32_t nCount = std::numeric_limits<uint32_t>::max(), bool fLegacy = false);


            /** Size
             *
             *  Gets the size of the memory pool.
             *
             **/
            uint32_t Size();


            /** Conflicts
             *
             *  Gets the size of the conflict ROOT set (mapConflicts + legacy
             *  conflicts). Parked dependents are intentionally excluded so
             *  BESTCHAIN's mempool_conflicts=N remains a root-health signal
             *  rather than a tail-length counter.
             *
             **/
            uint32_t Conflicts();


            /** ConflictDependents
             *
             *  Gets the number of parked conflict dependents (Option C DAG
             *  tails). Diagnostic/observability only.
             *
             **/
            uint32_t ConflictDependents();


            /** Rejected
             *
             *  True when hashTx was hard-rejected (mapRejected) during Accept.
             *  Soft failures (orphan, conflict, deferred-local-state, parked
             *  conflict-dependent) do not set this flag — LLP uses it to avoid
             *  ban-scoring peers for offering transactions that failed only
             *  against local mempool state rather than being intrinsically
             *  invalid.
             *
             *  @param[in] hashTx The transaction hash to probe.
             *
             *  @return true if Accept recorded a hard reject for hashTx.
             *
             **/
            bool Rejected(const uint512_t& hashTx) const;


            /** ComputeForkDivergence
             *
             *  [C1] Read-only diagnostic: computes how far the best chain has
             *  diverged from a genesis's on-disk expected predecessor
             *  transaction, without performing any rollback and without any
             *  side effects. It cannot authorize or perform a chain change.
             *
             *  @param[in] hashGenesis The genesis-id of the sigchain to check.
             *  @param[in] hashPrevTx The hashPrevTx the conflicting transaction
             *             expects as its predecessor.
             *
             *  @return populated ForkDivergenceInfo describing the divergence.
             *
             **/
            ForkDivergenceInfo ComputeForkDivergence(const uint256_t& hashGenesis, const uint512_t& hashPrevTx);


            /** ComputeForkDivergence
             *
             *  [C1] Overload that locates the earliest currently-conflicted
             *  transaction for hashGenesis in mapConflicts itself (rather than
             *  requiring the caller to already know hashPrevTx), for use by
             *  diagnostic callers such as the checkforkrecovery RPC that only
             *  have the genesis-id to go on.
             *
             *  @param[in] hashGenesis The genesis-id of the sigchain to check.
             *
             *  @return populated ForkDivergenceInfo describing the divergence;
             *          strError is set if no conflicted transaction is
             *          currently tracked for this genesis.
             *
             **/
            ForkDivergenceInfo ComputeForkDivergence(const uint256_t& hashGenesis);

        };

        extern Mempool mempool;
    }
}

#endif
