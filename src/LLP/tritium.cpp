/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#include <atomic>

#include <LLC/include/random.h>

#include <LLD/include/global.h>
#include <LLD/cache/binary_key.h>

#include <LLP/types/tritium.h>
#include <LLP/include/block_inventory_requests.h>
#include <LLP/include/global.h>
#include <LLP/include/falcon_constants.h>
#include <LLP/include/manager.h>
#include <LLP/include/stale_sync_diagnostics.h>
#include <LLP/templates/events.h>

#include <TAO/API/include/global.h>
#include <TAO/API/types/indexing.h>
#include <TAO/API/types/authentication.h>

#include <TAO/Operation/include/enum.h>
#include <TAO/Operation/include/execute.h>

#include <TAO/Register/include/build.h>
#include <TAO/Register/include/names.h>
#include <TAO/Register/types/object.h>

#include <TAO/Ledger/include/chainstate.h>
#include <TAO/Ledger/include/peer_height.h>
#include <TAO/Ledger/include/mining_readiness.h>
#include <TAO/Ledger/include/enum.h>
#include <TAO/Ledger/include/process.h>

#include <TAO/Ledger/types/client.h>
#include <TAO/Ledger/types/locator.h>
#include <TAO/Ledger/types/mempool.h>
#include <TAO/Ledger/types/merkle.h>
#include <TAO/Ledger/types/syncblock.h>
#include <TAO/Ledger/types/credentials.h>

#ifndef NO_WALLET
#include <Legacy/wallet/wallet.h>
#else
#include <Legacy/types/merkle.h>
#endif

#include <Legacy/include/evaluate.h>
#include <Legacy/include/constants.h>

#include <Util/include/args.h>
#include <Util/include/debug.h>
#include <Util/include/runtime.h>
#include <Util/include/version.h>


#include <algorithm>
#include <climits>
#include <memory>
#include <iomanip>
#include <bitset>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace LLP
{
    /* Inventory class to track recent relays with expiring cache. */
    TritiumNode::Inventory TritiumNode::tInventory;

    static BlockInventoryRequests blockInventoryRequests;

    static constexpr size_t MAX_PENDING_TX_REQUESTS_PER_PEER = 64;
    static constexpr size_t MAX_BLOCK_TX_RESPONSES_PER_PEER = 64;

    static bool DeferPeerBestRecoveryDuringSync()
    {
        if(TritiumNode::fSynchronized.load() || TAO::Ledger::nSyncSession.load() == 0)
            return false;

        const uint64_t nLast = TritiumNode::nLastTimeReceived.load();
        const uint64_t nNow = runtime::timestamp();
        return nLast != 0 && (nNow < nLast || nNow - nLast < 30);
    }


    /* [Option 3] Global cooldown timestamp for the periodic, chain-tip-independent
     * mempool conflict-reconciliation sweep (see EVENTS::GENERIC below). File-scope
     * with internal linkage rather than function-local static, so it is guaranteed
     * to be initialized once before any TritiumNode's event loop can reach it,
     * avoiding any ambiguity around function-local static initialization order in
     * a multi-threaded context. */
    static std::atomic<uint64_t> nLastConflictsSweep(0);


    /* Per-block-hash timestamp of the last "recovery cap exceeded" warning.
     * The capped-path warning fires once per block arrival per peer; without
     * throttling it generates hundreds of lines in a 2 ms window during a
     * multi-peer miss storm, contributing to the DataThread time-budget
     * overruns it is meant to help diagnose.
     *
     * Bounded to CAP_WARNING_THROTTLE_MAX_ENTRIES entries using the same
     * cheap clear-on-cap pattern already used for mapLastMissing. */
    static constexpr uint32_t CAP_WARNING_THROTTLE_MAX_ENTRIES = 256;
    static constexpr uint64_t CAP_WARNING_THROTTLE_SECONDS     = 60;
    static std::map<uint1024_t, uint64_t> mapCapWarningLastTime;

    /* Per-stale-session throttled diagnostics for ignored SYNC blocks.
     * Protected because multiple node connections can reject stale queued
     * blocks concurrently on separate DataThread contexts. */
    static std::mutex STALE_SYNC_WARNING_MUTEX;
    static std::map<uint64_t, StaleSyncWarningState> mapStaleSyncWarningStates;

    static bool CanFinalizeSyncFromPeer(const uint32_t nPeerHeight)
    {
        const uint32_t nLocalHeight = TAO::Ledger::ChainState::nBestHeight.load();
        return TAO::Ledger::ChainState::CanFinalizeSyncFromPeer(
            nLocalHeight, nPeerHeight,
            TAO::Ledger::ChainState::MaxSupportedPeerHeight(nLocalHeight));
    }


    /* Declaration of client mutex for synchronizing client mode transactions. */
    std::mutex TritiumNode::CLIENT_MUTEX;


    /* Declaration of sessions mutex. (private). */
    std::mutex TritiumNode::SESSIONS_MUTEX;


    /* Declaration of sessions sets. (private). */
    std::map<uint64_t, std::pair<uint32_t, uint32_t>> TritiumNode::mapSessions;


    /* Declaration of block height at the start of last sync. */
    std::atomic<uint32_t> TritiumNode::nSyncStart(0);


    /* Declaration of block height at the end of last sync. */
    std::atomic<uint32_t> TritiumNode::nSyncStop(0);


    /* Declaration of timer to track sync time */
    runtime::timer TritiumNode::SYNCTIMER;


    /* If node is completely sychronized. */
    std::atomic<bool> TritiumNode::fSynchronized(false);


    /* Last block that was processed. */
    std::atomic<uint64_t> TritiumNode::nLastTimeReceived(0);


    /* Remaining time left to finish syncing. */
    std::atomic<uint64_t> TritiumNode::nRemainingTime(0);


    /** This node's address, as seen by the peer **/
    memory::atomic<LLP::BaseAddress> TritiumNode::addrThis;


    /* GlobalGetBlockLimiter static member definitions.
     * Process-wide counters for the global ACTION::GET BLOCK rate cap.
     * Initialized to 0 so the first window starts on first use. */
    std::atomic<uint32_t> GlobalGetBlockLimiter::nGlobalBlockCount{0};
    std::atomic<uint64_t> GlobalGetBlockLimiter::nWindowStartMs{0};


    /** Default Constructor **/
    TritiumNode::TritiumNode()
    : BaseConnection<MessagePacket>()
    , fLoggedIn(false)
    , fAuthorized(false)
    , fInitialized(false)
    , nSubscriptions(0)
    , nNotifications(0)
    , setSubscriptions()
    , mapTritium      ()
    , mapLegacy       ()
    , nLastPing(0)
    , nLastSamples(0)
    , mapLatencyTracker()
    , hashGenesis(0)
    , nTrust(0)
    , nProtocolVersion(0)
    , nCurrentSession(0)
    , nCurrentHeight(0)
    , hashCheckpoint(0)
    , hashBestChain(0)
    , hashLastIndex(0)
    , nConsecutiveLastIndex(0)
    , nConsecutiveOrphans(0)
    , nConsecutiveFails(0)
    , strFullVersion()
    , nUnsubscribed(0)
    , nTriggerNonce(0)

    {
    }


    /** Constructor **/
    TritiumNode::TritiumNode(Socket SOCKET_IN, DDOS_Filter* DDOS_IN, bool fDDOSIn)
    : BaseConnection<MessagePacket>(SOCKET_IN, DDOS_IN, fDDOSIn)
    , fLoggedIn(false)
    , fAuthorized(false)
    , fInitialized(false)
    , nSubscriptions(0)
    , nNotifications(0)
    , setSubscriptions()
    , mapTritium      ()
    , mapLegacy       ()
    , nLastPing(0)
    , nLastSamples(0)
    , mapLatencyTracker()
    , hashGenesis(0)
    , nTrust(0)
    , nProtocolVersion(0)
    , nCurrentSession(0)
    , nCurrentHeight(0)
    , hashCheckpoint(0)
    , hashBestChain(0)
    , hashLastIndex(0)
    , nConsecutiveLastIndex(0)
    , nConsecutiveOrphans(0)
    , nConsecutiveFails(0)
    , strFullVersion()
    , nUnsubscribed(0)
    , nTriggerNonce(0)
    {
    }


    /** Constructor **/
    TritiumNode::TritiumNode(DDOS_Filter* DDOS_IN, bool fDDOSIn)
    : BaseConnection<MessagePacket>(DDOS_IN, fDDOSIn)
    , fLoggedIn(false)
    , fAuthorized(false)
    , fInitialized(false)
    , nSubscriptions(0)
    , nNotifications(0)
    , setSubscriptions()
    , mapTritium      ()
    , mapLegacy       ()
    , nLastPing(0)
    , nLastSamples(0)
    , mapLatencyTracker()
    , hashGenesis(0)
    , nTrust(0)
    , nProtocolVersion(0)
    , nCurrentSession(0)
    , nCurrentHeight(0)
    , hashCheckpoint(0)
    , hashBestChain(0)
    , hashLastIndex(0)
    , nConsecutiveLastIndex(0)
    , nConsecutiveOrphans(0)
    , nConsecutiveFails(0)
    , strFullVersion()
    , nUnsubscribed(0)
    , nTriggerNonce(0)
    {
    }


    /** Default Destructor **/
    TritiumNode::~TritiumNode()
    {
        blockInventoryRequests.RemovePeer(this);
        TAO::Ledger::ChainState::ForgetPeerHeight(this);
    }

    bool TritiumNode::QueueBlockGet(const uint1024_t& hash)
    {
        const auto reservation = blockInventoryRequests.Reserve(hash, this);
        if(reservation != BlockInventoryRequests::Result::Added)
            return reservation == BlockInventoryRequests::Result::Duplicate;

        try
        {
            const bool queued = config::fClient.load()
                ? PushMessage(ACTION::GET, uint8_t(SPECIFIER::CLIENT), uint8_t(TYPES::BLOCK), hash)
                : PushMessage(ACTION::GET, uint8_t(TYPES::BLOCK), hash);
            if(!queued)
                blockInventoryRequests.Remove(hash, this, true);
            else
                blockInventoryRequests.Sent(hash, this);
            return queued;
        }
        catch(...)
        {
            blockInventoryRequests.Remove(hash, this, true);
            throw;
        }
    }


    /** Virtual Functions to Determine Behavior of Message LLP. **/
    void TritiumNode::Event(uint8_t EVENT, uint32_t LENGTH)
    {
        switch(EVENT)
        {
            /* Once a new connection is established, this event is fired off. */
            case EVENTS::CONNECT:
            {
                blockInventoryRequests.RemovePeer(this);
                TAO::Ledger::ChainState::ForgetPeerHeight(this);
                m_peerBestRetry.Reset();
                m_miningTipReports.Reset();

                /* Check for incoming connections for -client mode. */
                if(config::fClient.load() && !fOUTGOING)
                {
                    debug::drop(NODE, "Incoming connections disabled in -client mode");
                    break;
                }

                debug::log(0, NODE, fOUTGOING ? "Outgoing" : "Incoming", " Connection Established");

                /* Set the laset ping time. */
                nLastPing    = runtime::unifiedtimestamp();

                /* Respond with version message if incoming connection. */
                if(fOUTGOING)
                {
                    /* If we are on version 3.1, we want to send their address on connect. */
                    if(MinorVersion(LLP::PROTOCOL_VERSION, 3) >= 1) //3 is major version, 1 is minor (3.1)
                    {
                        /* Respond with version message. */
                        PushMessage(
                            ACTION::VERSION,
                            PROTOCOL_VERSION,
                            SESSION_ID,
                            version::CLIENT_VERSION_BUILD_STRING,
                            BaseAddress(GetAddress())
                        );
                    }
                    else
                    {
                        /* Respond with version message. */
                        PushMessage(
                            ACTION::VERSION,
                            PROTOCOL_VERSION,
                            SESSION_ID,
                            version::CLIENT_VERSION_BUILD_STRING
                        );
                    }
                }


                break;
            }

            /* Once the packet header is completed, this event is fired off. */
            case EVENTS::HEADER:
            {
                /* Check for initialization. */
                if(nCurrentSession == 0 && nProtocolVersion == 0 && INCOMING.MESSAGE != ACTION::VERSION && DDOS)
                    DDOS->rSCORE += 25;

                break;
            }

            /* Once a chuck of data is read into the packet, this event is fired off. */
            case EVENTS::PACKET:
            {
                /* Check a packet's validity once it is finished being read. */
                if(Incoming())
                {
                    /* Give higher score for Bad Packets. */
                    if(INCOMING.Complete() && !INCOMING.IsValid() && DDOS)
                        DDOS->rSCORE += 15;
                }

                /* Dump packet hex if it has completed reading. */
                if(INCOMING.Complete())
                {
                    if(config::nVerbose >= 5)
                        PrintHex(INCOMING.GetBytes());
                }

                break;
            }


            /* Processed event is used for events triggers. */
            case EVENTS::PROCESSED:
            {
                break;
            }


            case EVENTS::GENERIC:
            {
                if(config::fShutdown.load())
                    return;

                if(nCurrentSession != 0 && !config::fSuspended.load())
                {
                    for(const auto& hash : blockInventoryRequests.Pending(this))
                    {
                        const bool known = config::fClient.load()
                            ? LLD::Client->HasBlock(hash) : LLD::Ledger->HasBlock(hash);
                        if(known)
                        {
                            blockInventoryRequests.Remove(hash, this);
                            continue;
                        }
                        bool queued = false;
                        try
                        {
                            queued = QueueBlockGet(hash);
                        }
                        catch(...)
                        {
                            blockInventoryRequests.Defer(hash, this);
                            throw;
                        }
                        if(!queued)
                        {
                            if(!blockInventoryRequests.Defer(hash, this))
                                debug::log(2, NODE, "block inventory retry overflow; retaining queued inventory");
                            blockInventoryRequests.RotatePending(hash, this);
                        }
                    }
                }

                /* Check if no version message within first 5 seconds. */
                if(nCurrentSession == 0 && nLastPing + 10 < runtime::unifiedtimestamp())
                {
                    /* We want to iterate our DDOS values here. */
                    if(DDOS && fDDOS.load())
                        DDOS->rSCORE += 500; //make a high penalty for doing this

                    /* Give some debug info that node didn't give version message. */
                    debug::notice(NODE, "no version message in first 10 seconds");

                    /* Disconnect the node and return from events. */
                    Disconnect();
                    return;
                }

                /* Handle sending the pings to remote node.. */
                if(nCurrentSession != 0 && nLastPing + 15 < runtime::unifiedtimestamp())
                {
                    /* Create a random nonce. */
                    uint64_t nNonce = LLC::GetRand();
                    nLastPing = runtime::unifiedtimestamp();

                    /* Keep track of latency for this ping. */
                    mapLatencyTracker.insert(std::pair<uint64_t, runtime::timer>(nNonce, runtime::timer()));
                    mapLatencyTracker[nNonce].Start();

                    /* Push new message. */
                    PushMessage(ACTION::PING, nNonce);

                    /* Retry failed orphan GETs even while the chain is syncing. */
                    if(!config::fSuspended.load() && Connected())
                        TAO::Ledger::mempool.RetryOrphanRequests(*this);

                    /* Rebroadcast transactions. */
                    if(!TAO::Ledger::ChainState::Synchronizing())
                    {
                        #ifndef NO_WALLET
                        if(!config::fClient.load())
                            Legacy::Wallet::Instance().ResendWalletTransactions();
                        #endif

                        /* [Option 3] Periodic, chain-tip-independent mempool
                         * conflict-reconciliation sweep. Mempool::Check()'s
                         * eviction/re-admission pass over mapConflicts previously
                         * only ran after a block successfully connected to the
                         * best chain, so a stalled tip (stuck fork, weak network
                         * with no recently mined blocks) meant mapConflicts was
                         * never pruned or re-tested against disk. This fires on
                         * a fixed global cadence guarded by a single shared
                         * timestamp (not per-connection), regardless of how many
                         * peers are connected or whether new blocks are arriving. */
                        const uint64_t nNowSweep = runtime::unifiedtimestamp();
                        uint64_t nLastSweep      = nLastConflictsSweep.load();

                        /* Compute the elapsed time as a signed delta rather than
                         * comparing the raw uint64_t timestamps directly: if the
                         * system clock ever moves backward (e.g. an NTP
                         * correction), nNowSweep < nLastSweep and an unsigned
                         * subtraction would wrap around to a huge positive value,
                         * making the sweep appear "not due" indefinitely instead
                         * of firing correctly. */
                        const int64_t nDeltaSweep = static_cast<int64_t>(nNowSweep) - static_cast<int64_t>(nLastSweep);

                        /* fClockWentBackward: the clock moved backward since the
                         * last sweep, so treat the sweep as immediately due
                         * rather than waiting out a bogus (huge) unsigned delta.
                         * fIntervalElapsed: the normal case, enough real time has
                         * passed since the last sweep. Only evaluated once
                         * fClockWentBackward is false, so the cast to uint64_t
                         * below is always operating on a non-negative value. */
                        const bool fClockWentBackward = (nDeltaSweep < 0);
                        const bool fIntervalElapsed    = !fClockWentBackward
                            && (static_cast<uint64_t>(nDeltaSweep) >= TAO::Ledger::CONFLICTS_SWEEP_INTERVAL_SECONDS);

                        if(fClockWentBackward || fIntervalElapsed)
                        {
                            if(nLastConflictsSweep.compare_exchange_strong(nLastSweep, nNowSweep))
                                TAO::Ledger::mempool.Check();
                        }
                    }
                }

                /* Handle subscribing to events from other nodes. */
                if(!fInitialized.load() && fSynchronized.load() && nCurrentSession != 0)
                {
                    /* Simple log to let us know we are making the subscription requests. */
                    debug::log(1, NODE, "Initializing Subscriptions for ", std::hex, nCurrentSession);

                    /* Grab list of memory pool transactions. */
                    if(!config::fClient.load())
                    {
                        /* Subscribe to notifications. */
                        Subscribe(
                               SUBSCRIPTION::BESTCHAIN
                             | SUBSCRIPTION::BESTHEIGHT
                             | SUBSCRIPTION::CHECKPOINT
                             | SUBSCRIPTION::BLOCK
                             | SUBSCRIPTION::TRANSACTION
                        );

                        #ifndef DEBUG_MISSING
                        PushMessage(ACTION::LIST, uint8_t(TYPES::MEMPOOL));
                        #endif
                    }
                    else
                    {
                        /* Subscribe to notifications. */
                        Subscribe(
                               SUBSCRIPTION::BESTCHAIN
                             | SUBSCRIPTION::BESTHEIGHT
                             | SUBSCRIPTION::BLOCK
                        );
                    }

                    /* Set node as initialized. */
                    fInitialized.store(true);
                }

                /* Retry a still-unresolved advertised tip without waiting for
                 * another block notification or inventory response. */
                if(nCurrentSession != 0 && !config::fShutdown.load()
                && m_peerBestRetry.RefreshDue())
                    Subscribe(SUBSCRIPTION::BESTCHAIN | SUBSCRIPTION::BESTHEIGHT);

                if(LLD::Ledger && nCurrentSession != 0 && hashBestChain != 0
                && !DeferPeerBestRecoveryDuringSync()
                && hashBestChain != TAO::Ledger::ChainState::hashBestChain.load())
                {
                    if(m_peerBestRetry.Due())
                        TAO::Ledger::AttemptPeerBestChainRecovery(
                            hashBestChain, nCurrentHeight, NODE.c_str(), this);
                    else if(m_peerBestRetry.BlockDue())
                        TAO::Ledger::RequestBestChainBranchRecovery(
                            hashBestChain, nCurrentHeight, NODE.c_str(), this,
                            nullptr, false, /*fNearTipOnly=*/true);
                }
                else if(hashBestChain != 0
                     && hashBestChain == TAO::Ledger::ChainState::hashBestChain.load())
                    m_peerBestRetry.Resolved();
                TryFinalizeSync();


                /* Disable AUTH for older protocol versions. */
                if(nProtocolVersion >= MIN_TRITIUM_VERSION && config::fClient.load() && !fLoggedIn.load() && fOUTGOING)
                {
                    /* Generate an AUTH message to send to all peers */
                    DataStream ssMessage = LLP::TritiumNode::GetAuth(true);
                    if(ssMessage.size() > 0)
                    {
                        /* Authorize before we subscribe. */
                        WritePacket(NewMessage(ACTION::AUTH, ssMessage));
                        fLoggedIn.store(true);
                    }
                }


                /* Unreliabilitiy re-requesting (max time since getblocks) */
                if(TAO::Ledger::ChainState::Synchronizing()
                && nCurrentSession == TAO::Ledger::nSyncSession.load()
                && nCurrentSession != 0
                && nLastTimeReceived.load() + 60 < runtime::timestamp())
                {
                    debug::log(0, NODE, "Sync Node Timeout");

                    /* Switch to a new node. */
                    SwitchNode();

                    /* Reset the event timeouts. */
                    nLastTimeReceived.store(runtime::timestamp());
                }

                break;
            }

            /* Once a connection is terminated, this event will be fired off. */
            case EVENTS::DISCONNECT:
            {
                blockInventoryRequests.RemovePeer(this);
                TAO::Ledger::ChainState::ForgetPeerHeight(this);
                m_peerBestRetry.Reset();
                m_miningTipReports.Reset();

                /* Track whether to mark as failure or dropped. */
                uint8_t nState = ConnectState::DROPPED;

                /* Debut output. */
                std::string strReason;
                switch(LENGTH)
                {
                    /* Casual timeout event. */
                    case DISCONNECT::TIMEOUT:
                        strReason = "Timeout";
                        nState    = ConnectState::DROPPED;
                        break;

                    /* Generic errors catch all. */
                    case DISCONNECT::ERRORS:
                        strReason = "Errors";
                        nState    = ConnectState::DROPPED;
                        break;

                    /* Socket related for POLLERR. */
                    case DISCONNECT::POLL_ERROR:
                        strReason = "Poll Error";
                        nState    = ConnectState::DROPPED;
                        break;

                    /* Special condition for linux where there's presumed data that can't be read, causing large CPU usage. */
                    case DISCONNECT::POLL_EMPTY:
                        strReason = "Unavailable";
                        nState    = ConnectState::DROPPED;
                        break;

                    /* Distributed Denial Of Service score threshold. */
                    case DISCONNECT::DDOS:
                        strReason = "DDOS";
                        break;

                    /* Forced disconnects come from returning false in ProcessPacket(). */
                    case DISCONNECT::FORCE:
                        strReason = "Force";
                        nState    = ConnectState::DROPPED;
                        break;

                    /* Graceful disconnect from peer's socket. */
                    case DISCONNECT::PEER:
                        strReason = "Peer Hangup";
                        nState    = ConnectState::DROPPED;
                        break;

                    /* Buffer flood control, triggered when MAX_SEND_BUFFER is exceeded. */
                    case DISCONNECT::BUFFER:
                        strReason = "Flood Control";
                        nState    = ConnectState::DROPPED;
                        break;

                    /* Buffer Flood control, triggered when buffer is full but remote node isn't reading the data. */
                    case DISCONNECT::TIMEOUT_WRITE:
                        strReason = "Flood Control Timeout";
                        nState    = ConnectState::DROPPED;
                        break;

                    /* Default catch-all errors. */
                    default:
                        strReason = "Unknown";
                        nState    = ConnectState::DROPPED;
                        break;
                }

                /* Debug output for node disconnect. */
                debug::log(0, NODE, fOUTGOING ? "Outgoing" : "Incoming",
                    " Disconnected (", strReason, ")");

                /* Update address status. */
                const BaseAddress& addr = GetAddress();
                if(TRITIUM_SERVER->GetAddressManager() && TRITIUM_SERVER->GetAddressManager()->Has(addr))
                    TRITIUM_SERVER->GetAddressManager()->AddAddress(addr, nState);

                /* Check if we need to switch sync nodes. */
                if(nCurrentSession != 0)
                {
                    /* Handle if sync node is disconnected and this is not a duplicate connection. */
                    if(nCurrentSession == TAO::Ledger::nSyncSession.load())
                    {
                        /* Debug output for node disconnect. */
                        debug::log(0, NODE, "Sync Node Disconnected (", strReason, ")");

                        SwitchNode();
                    }

                    /* Critical Section changing mapSessions. */
                    { LOCK(SESSIONS_MUTEX);

                        /* Free the session as long as it is not a duplicate connection that we are closing. */
                        if(mapSessions.count(nCurrentSession))
                            mapSessions.erase(nCurrentSession);
                    }

                    {
                        std::lock_guard<std::mutex> lock(STALE_SYNC_WARNING_MUTEX);
                        ResetStaleSyncWarningEvent(mapStaleSyncWarningStates, nCurrentSession);
                    }

                    /* Reset session value. */
                    nCurrentSession = 0;
                }

                {
                    LOCK(m_txRespWindowMutex);
                    m_pendingTxRequests.clear();
                    m_blockTxResponses.clear();
                    m_nextBlockWindowWarning = {};
                    m_nDeferredBlockWindowRequests = 0;
                }

                /* Reset session, notifications, subscriptions etc */
                nUnsubscribed   = 0;
                nNotifications  = 0;

                /* Clear our syncing maps. */
                mapLegacy.clear();
                mapTritium.clear();

                break;
            }
        }
    }


    /** Main message handler once a packet is recieved. **/
    bool TritiumNode::ProcessPacket()
    {
        /* Deserialize the packeet from incoming packet payload. */
        DataStream ssPacket(INCOMING.DATA, SER_NETWORK, PROTOCOL_VERSION);
        switch(INCOMING.MESSAGE)
        {
            /* Handle for the version command. */
            case ACTION::VERSION:
            {
                /* Check for duplicate version messages. */
                if(nCurrentSession != 0)
                    return debug::drop(NODE, "duplicate version message");

                /* Hard requirement for version. */
                ssPacket >> nProtocolVersion;

                /* Check versions. */
                if(nProtocolVersion < MIN_PROTO_VERSION)
                    return debug::drop(NODE, "connection using obsolete protocol version");

                /* Client mode only wants connections to correct version. */
                if(config::fClient.load() && nProtocolVersion < MIN_TRITIUM_CLIENT_VERSION)
                {
                    /* Remove address from address manager. */
                    if(TRITIUM_SERVER->GetAddressManager())
                        TRITIUM_SERVER->GetAddressManager()->RemoveAddress(GetAddress());

                    return debug::drop(NODE, "-client mode requires version ", MIN_TRITIUM_CLIENT_VERSION);
                }

                /* Get the current session-id. */
                uint64_t nSessionCheck = 0;
                ssPacket >> nSessionCheck;

                /* Check for invalid session-id. */
                if(nSessionCheck == 0)
                    return debug::drop(NODE, "invalid session-id");

                /* Check for a connect to self. */
                if(nSessionCheck == SESSION_ID)
                {
                    /* Cache self-address in the banned list of the Address Manager. */
                    if(TRITIUM_SERVER->GetAddressManager())
                        TRITIUM_SERVER->GetAddressManager()->Ban(GetAddress());

                    return debug::drop(NODE, "connected to self");
                }

                /* Check if session is already connected. */
                {
                    LOCK(SESSIONS_MUTEX);
                    if(mapSessions.count(nSessionCheck))
                        return debug::drop(NODE, "duplicate connection");

                    /* Set this to the current session. */
                    mapSessions[nSessionCheck] = std::make_pair(nDataThread, nDataIndex);
                }

                /* Set our nCurrentSession after duplicate checks so we don't get false positives to switch sync nodes. */
                nCurrentSession = nSessionCheck;

                /* Get the version string. */
                ssPacket >> strFullVersion;

                /* Handle augmenting Tritium Protocol with new minor version 3.1. */
                if(MinorVersion(nProtocolVersion, 3) >= 1) //NOTE: 3 is for major version 3, we want to check against minor (0.1)
                {
                    /* Deserialize the address. */
                    BaseAddress addr;
                    ssPacket >> addr;

                    /* Set our internal address value if possible. */
                    BaseAddress addrCurrent = addrThis.load();
                    if(!addrCurrent.IsValid())
                    {
                        addrThis.store(addr);
                        debug::log(0, NODE, "ACTION::VERSION set current address as ", addr.ToStringIP());
                    }
                    else if(addrCurrent != addr)
                    {
                        //addrCurrent = addr;
                        if(config::nVerbose >= 3)
                            debug::warning(NODE, "ACTION::VERSION conflicting address ", addr.ToStringIP(), " != ", addrCurrent.ToStringIP()); //TODO: vAddrThis: can have multiple addr (IPv4/6, LTE, Wifi, etc.)
                    }

                    /* Respond with version message if incoming connection. */
                    if(Incoming())
                    {
                        /* Respond with version message. */
                        PushMessage(
                            ACTION::VERSION,
                            PROTOCOL_VERSION,
                            SESSION_ID,
                            version::CLIENT_VERSION_BUILD_STRING,
                            BaseAddress(GetAddress())
                        );
                    }

                    /* Special check for -client modes. */
                    else if(config::fClient.load() && LLP::LOOKUP_SERVER)
                    {
                        /* Get a copy of our current address. */
                        const std::string strAddress =
                            GetAddress().ToStringIP();

                        /* Check that this node has a valid lookup server active. */
                        std::shared_ptr<LLP::LookupNode> pConnection;
                        if(!LLP::LOOKUP_SERVER->ConnectNode(strAddress, pConnection))
                        {
                            /* Delete this from manager. */
                            if(LLP::TRITIUM_SERVER->GetAddressManager())
                                LLP::TRITIUM_SERVER->GetAddressManager()->Ban(GetAddress());

                            return false;
                        }
                    }
                }
                else
                {
                    /* Respond with version message if incoming connection. */
                    if(Incoming())
                    {
                        /* Respond with version message. */
                        PushMessage(
                            ACTION::VERSION,
                            PROTOCOL_VERSION,
                            SESSION_ID,
                            version::CLIENT_VERSION_BUILD_STRING
                        );
                    }
                }


                /* Add to address manager. */
                if(TRITIUM_SERVER->GetAddressManager())
                    TRITIUM_SERVER->GetAddressManager()->AddAddress(GetAddress(), ConnectState::CONNECTED);

                #ifdef DEBUG_MISSING
                fSynchronized.store(true);
                #endif


                /* If not synchronized and making an outbound connection, start the sync */
                if(!fSynchronized.load())
                {
                    /* See if this is a local testnet, in which case we will allow a sync on incoming or outgoing */
                    const bool fLocalTestnet =
                        (config::fTestNet.load() && !config::GetBoolArg("-dns", true));

                    /* Check if we need to override sync process. */
                    if(!config::GetBoolArg("-sync", true) || fLocalTestnet) //hard value to rely on if needed
                        fSynchronized.store(true);

                    /* Start sync on startup, or override any legacy syncing currently in process. */
                    else if(TAO::Ledger::nSyncSession.load() == 0 && !Incoming())
                    {
                        /* Initiate the sync process */
                        Sync();
                    }
                }

                /* Relay to subscribed nodes a new connection was seen. */
                TRITIUM_SERVER->Relay
                (
                    ACTION::NOTIFY,
                    uint8_t(TYPES::ADDRESS),
                    BaseAddress(GetAddress())
                );

                /* Subscribe to address notifications only. */
                Subscribe(SUBSCRIPTION::ADDRESS);

                break;
            }


            /* Handle for auth / deauthcommand. */
            case ACTION::AUTH:
            case ACTION::DEAUTH:
            {
                /* Disable AUTH for older protocol versions. */
                if(nProtocolVersion < MIN_TRITIUM_VERSION)
                    return true;

                /* Check for client mode since this method should never be called except by a client. */
                if(config::fClient.load())
                    return debug::drop(NODE, "ACTION::AUTH disabled in -client mode");

                /* Disable AUTH messages when synchronizing. */
                if(TAO::Ledger::ChainState::Synchronizing())
                    return true;

                /* Hard requirement for genesis. */
                ssPacket >> hashGenesis;

                /* Get the signature information. */
                if(hashGenesis == 0)
                    return debug::drop(NODE, "ACTION::AUTH: cannot authorize with reserved genesis");

                /* Get the timestamp */
                uint64_t nTimestamp;
                ssPacket >> nTimestamp;

                /* Track our difference as a signed int for (+) values indicating older message. */
                if(nTimestamp > runtime::unifiedtimestamp() || nTimestamp < runtime::unifiedtimestamp() - 10)
                    return debug::drop(NODE, "ACTION::AUTH: message is stale by ", int64_t(runtime::unifiedtimestamp() - nTimestamp), " seconds");

                /* Get the nonce */
                uint64_t nNonce = 0;
                ssPacket >> nNonce;

                /* Check the nNonce for expected values. */
                if(nNonce != nCurrentSession)
                    return debug::drop(NODE, "ACTION::AUTH: invalid session-id ", nNonce);

                /* Get the public key. */
                //std::vector<uint8_t> vchPubKey;
                //ssPacket >> vchPubKey;

                /* Build the byte stream from genesis+nonce in order to verify the signature */
                DataStream ssCheck(SER_NETWORK, PROTOCOL_VERSION);
                ssCheck << hashGenesis << nTimestamp << nNonce;

                /* Get a hash of the data. */
                //uint256_t hashCheck = LLC::SK256(ssCheck.begin(), ssCheck.end());

                /* Get the signature. */
                //std::vector<uint8_t> vchSig;
                //ssPacket >> vchSig;

                /* Verify the signature */
                //if(!TAO::Ledger::Credentials::Verify(hashGenesis, "network", hashCheck.GetBytes(), vchPubKey, vchSig))
                //    return debug::drop(NODE, "ACTION::AUTH: invalid transaction signature");

                /* Set to authorized node if passed all cryptographic checks. */
                if(INCOMING.MESSAGE == ACTION::AUTH)
                {
                    /* Get the trust object register. */
                    //TAO::Register::Object trust;
                    //if(!LLD::Register->ReadState(TAO::Register::Address(std::string("trust"),
                    //    hashGenesis, TAO::Register::Address::TRUST), trust, TAO::Ledger::FLAGS::MEMPOOL))
                    //    return debug::drop(NODE, "ACTION::AUTH: authorization failed, missing trust register");

                    /* Parse the object. */
                    //if(!trust.Parse())
                    //    return debug::drop(NODE, "ACTION::AUTH: failed to parse trust register");

                    /* Set as authorized and respond with acknowledgement. */
                    fAuthorized = true;
                    PushMessage(RESPONSE::AUTHORIZED, hashGenesis);

                    /* Set the node's current trust score. */
                    //nTrust = trust.get<uint64_t>("trust");

                    debug::log(0, NODE, "ACTION::AUTH: ", hashGenesis.SubString(), " AUTHORIZATION ACCEPTED");
                }
                else if(INCOMING.MESSAGE == ACTION::DEAUTH)
                {
                    /* Set deauthorization flag. */
                    fAuthorized = false;

                    /* Reset sigchain specific values. */
                    hashGenesis = 0;
                    nTrust = 0;

                    debug::log(0, NODE, "ACTION::DEAUTH: ", hashGenesis.SubString(), " DE-AUTHORIZATION ACCEPTED");
                }

                break;
            }


            /* Positive AUTH response. */
            case RESPONSE::AUTHORIZED:
            {
                /* Grab the genesis. */
                uint256_t hashSigchain;
                ssPacket >> hashSigchain;

                /* Subscribe to sigchain events now. */
                Subscribe(SUBSCRIPTION::SIGCHAIN);

                debug::log(0, NODE, "RESPONSE::AUTHORIZED: ", hashSigchain.SubString(), " AUTHORIZATION ACCEPTED");

                break;
            }


            /* Handle for the subscribe command. */
            case ACTION::SUBSCRIBE:
            case ACTION::UNSUBSCRIBE:
            case RESPONSE::UNSUBSCRIBED:
            {
                /* Let node know it unsubscribed successfully. */
                if(INCOMING.MESSAGE == RESPONSE::UNSUBSCRIBED)
                {
                    /* Check for unsoliced messages. */
                    if(nUnsubscribed == 0)
                        return debug::drop(NODE, "unsolicted RESPONSE::UNSUBSCRIBE");

                    /* Reset the timer. */
                    nUnsubscribed = 0;
                }

                uint16_t nTipNotifications = 0;

                /* Set our max items we can get to 100 per packet. */
                uint32_t nLimits = 0;
                while(!ssPacket.End())
                {
                    /* Check our internal limits now. */
                    if(++nLimits > ACTION::SUBSCRIBE_MAX_ITEMS)
                        return debug::drop(NODE, "ACTION::SUBSCRIBE_MAX_ITEMS reached ", VARIABLE(nLimits));

                    /* Read the type. */
                    uint8_t nType = 0;
                    ssPacket >> nType;

                    /* Switch based on type. */
                    switch(nType)
                    {
                        /* Subscribe to getting blocks. */
                        case TYPES::BLOCK:
                        {
                            /* Subscribe. */
                            if(INCOMING.MESSAGE == ACTION::SUBSCRIBE)
                            {
                                /* Set the block flag. */
                                nNotifications |= SUBSCRIPTION::BLOCK;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::SUBSCRIBE::BLOCK: ", std::bitset<16>(nNotifications));
                            }
                            else if(INCOMING.MESSAGE == ACTION::UNSUBSCRIBE)
                            {
                                /* Unset the block flag. */
                                nNotifications &= ~SUBSCRIPTION::BLOCK;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::UNSUBSCRIBE::BLOCK: ", std::bitset<16>(nNotifications));
                            }
                            else
                            {
                                /* Unset the block flag. */
                                nSubscriptions &= ~SUBSCRIPTION::BLOCK;

                                /* Debug output. */
                                debug::log(3, NODE, "RESPONSE::UNSUBSCRIBED::BLOCK: ", std::bitset<16>(nSubscriptions));
                            }

                            break;
                        }

                        /* Subscribe to getting transactions. */
                        case TYPES::TRANSACTION:
                        {
                            /* Subscribe. */
                            if(INCOMING.MESSAGE == ACTION::SUBSCRIBE)
                            {
                                /* Set the block flag. */
                                nNotifications |= SUBSCRIPTION::TRANSACTION;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::SUBSCRIBE::TRANSACTION: ", std::bitset<16>(nNotifications));
                            }
                            else if(INCOMING.MESSAGE == ACTION::UNSUBSCRIBE)
                            {
                                /* Unset the transaction flag. */
                                nNotifications &= ~SUBSCRIPTION::TRANSACTION;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::UNSUBSCRIBE::TRANSACTION: ", std::bitset<16>(nNotifications));
                            }
                            else
                            {
                                /* Unset the transaction flag. */
                                nSubscriptions &= ~SUBSCRIPTION::TRANSACTION;

                                /* Debug output. */
                                debug::log(3, NODE, "RESPONSE::UNSUBSCRIBED::TRANSACTION: ", std::bitset<16>(nSubscriptions));
                            }

                            break;
                        }

                        /* Subscribe to getting best height. */
                        case TYPES::BESTHEIGHT:
                        {
                            /* Subscribe. */
                            if(INCOMING.MESSAGE == ACTION::SUBSCRIBE)
                            {
                                /* Set the best height flag. */
                                nNotifications |= SUBSCRIPTION::BESTHEIGHT;

                                nTipNotifications |= SUBSCRIPTION::BESTHEIGHT;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::SUBSCRIBE::BESTHEIGHT: ", std::bitset<16>(nNotifications));
                            }
                            else if(INCOMING.MESSAGE == ACTION::UNSUBSCRIBE)
                            {
                                /* Unset the height flag. */
                                nNotifications &= ~SUBSCRIPTION::BESTHEIGHT;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::UNSUBSCRIBE::BESTHEIGHT: ", std::bitset<16>(nNotifications));
                            }
                            else
                            {
                                /* Unset the height flag. */
                                nSubscriptions &= ~SUBSCRIPTION::BESTHEIGHT;

                                /* Debug output. */
                                debug::log(3, NODE, "RESPONSE::UNSUBSCRIBED::BESTHEIGHT: ", std::bitset<16>(nSubscriptions));
                            }

                            break;
                        }

                        /* Subscribe to getting checkpoints. */
                        case TYPES::CHECKPOINT:
                        {
                            /* Subscribe. */
                            if(INCOMING.MESSAGE == ACTION::SUBSCRIBE)
                            {
                                /* Set the checkpoints flag. */
                                nNotifications |= SUBSCRIPTION::CHECKPOINT;

                                /* Notify node of current block height. */
                                PushMessage(ACTION::NOTIFY,
                                    uint8_t(TYPES::CHECKPOINT), TAO::Ledger::ChainState::hashCheckpoint.load());

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::SUBSCRIBE::CHECKPOINT: ", std::bitset<16>(nNotifications));
                            }
                            else if(INCOMING.MESSAGE == ACTION::UNSUBSCRIBE)
                            {
                                /* Unset the checkpoints flag. */
                                nNotifications &= ~SUBSCRIPTION::CHECKPOINT;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::UNSUBSCRIBE::CHECKPOINT: ", std::bitset<16>(nNotifications));
                            }
                            else
                            {
                                /* Unset the checkpoints flag. */
                                nSubscriptions &= ~SUBSCRIPTION::CHECKPOINT;

                                /* Debug output. */
                                debug::log(3, NODE, "RESPONSE::UNSUBSCRIBED::CHECKPOINT: ", std::bitset<16>(nSubscriptions));
                            }

                            break;
                        }

                        /* Subscribe to getting addresses. */
                        case TYPES::ADDRESS:
                        {
                            /* Subscribe. */
                            if(INCOMING.MESSAGE == ACTION::SUBSCRIBE)
                            {
                                /* Set the address flag. */
                                nNotifications |= SUBSCRIPTION::ADDRESS;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::SUBSCRIBE::ADDRESS: ", std::bitset<16>(nNotifications));
                            }
                            else if(INCOMING.MESSAGE == ACTION::UNSUBSCRIBE)
                            {
                                /* Unset the address flag. */
                                nNotifications &= ~SUBSCRIPTION::ADDRESS;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::UNSUBSCRIBE::ADDRESS: ", std::bitset<16>(nNotifications));
                            }
                            else
                            {
                                /* Unset the address flag. */
                                nSubscriptions &= ~SUBSCRIPTION::ADDRESS;

                                /* Debug output. */
                                debug::log(3, NODE, "RESPONSE::UNSUBSCRIBED::ADDRESS: ", std::bitset<16>(nSubscriptions));
                            }

                            break;
                        }

                        /* Subscribe to getting last index on list commands. */
                        case TYPES::LASTINDEX:
                        {
                            /* Subscribe. */
                            if(INCOMING.MESSAGE == ACTION::SUBSCRIBE)
                            {
                                /* Check for client mode since this method should never be called except by a client. */
                                if(config::fClient.load())
                                    return debug::drop(NODE, "ACTION::SUBSCRIBE::LASTINDEX disabled in -client mode");

                                /* Set the last flag. */
                                nNotifications |= SUBSCRIPTION::LASTINDEX;

                                /* Clear our maps when a node unsubscribes here. */
                                mapTritium.clear();
                                mapLegacy.clear();

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::SUBSCRIBE::LAST: ", std::bitset<16>(nNotifications));
                            }
                            else if(INCOMING.MESSAGE == ACTION::UNSUBSCRIBE)
                            {
                                /* Check for client mode since this method should never be called except by a client. */
                                if(config::fClient.load())
                                    return debug::drop(NODE, "ACTION::UNSUBSCRIBE::LASTINDEX disabled in -client mode");

                                /* Unset the last flag. */
                                nNotifications &= ~SUBSCRIPTION::LASTINDEX;

                                /* Clear our maps when a node unsubscribes here. */
                                mapTritium.clear();
                                mapLegacy.clear();

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::UNSUBSCRIBE::LAST: ", std::bitset<16>(nNotifications));
                            }
                            else
                            {
                                /* Unset the last flag. */
                                nSubscriptions &= ~SUBSCRIPTION::LASTINDEX;

                                /* Debug output. */
                                debug::log(3, NODE, "RESPONSE::UNSUBSCRIBED::LASTINDEX: ", std::bitset<16>(nSubscriptions));
                            }

                            break;
                        }

                        /* Subscribe to getting transactions. */
                        case TYPES::BESTCHAIN:
                        {
                            /* Subscribe. */
                            if(INCOMING.MESSAGE == ACTION::SUBSCRIBE)
                            {
                                /* Set the best chain flag. */
                                nNotifications |= SUBSCRIPTION::BESTCHAIN;

                                nTipNotifications |= SUBSCRIPTION::BESTCHAIN;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::SUBSCRIBE::BESTCHAIN: ", std::bitset<16>(nNotifications));
                            }
                            else if(INCOMING.MESSAGE == ACTION::UNSUBSCRIBE)
                            {
                                /* Unset the bestchain flag. */
                                nNotifications &= ~SUBSCRIPTION::BESTCHAIN;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::UNSUBSCRIBE::BESTCHAIN: " , std::bitset<16>(nNotifications));
                            }
                            else
                            {
                                /* Unset the bestchain flag. */
                                nSubscriptions &= ~SUBSCRIPTION::BESTCHAIN;

                                /* Debug output. */
                                debug::log(3, NODE, "RESPONSE::UNSUBSCRIBED::BESTCHAIN: ", std::bitset<16>(nSubscriptions));
                            }

                            break;
                        }


                        /* Subscribe to getting transactions. */
                        case TYPES::SIGCHAIN:
                        {
                            /* Check for available protocol version. */
                            if(nProtocolVersion < MIN_TRITIUM_VERSION)
                                return true;

                            /* Check that node is logged in. */
                            if(!fAuthorized || hashGenesis == 0)
                                return debug::drop(NODE, "ACTION::SUBSCRIBE::SIGCHAIN: Access Denied");

                            /* Subscribe. */
                            if(INCOMING.MESSAGE == ACTION::SUBSCRIBE)
                            {
                                /* Check for client mode since this method should never be called except by a client. */
                                if(config::fClient.load())
                                    return debug::drop(NODE, "ACTION::SUBSCRIBE::SIGCHAIN disabled in -client mode");

                                /* Set the best chain flag. */
                                nNotifications |= SUBSCRIPTION::SIGCHAIN;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::SUBSCRIBE::SIGCHAIN: ", std::bitset<16>(nNotifications));
                            }
                            else if(INCOMING.MESSAGE == ACTION::UNSUBSCRIBE)
                            {
                                /* Check for client mode since this method should never be called except by a client. */
                                if(config::fClient.load())
                                    return debug::drop(NODE, "ACTION::UNSUBSCRIBE::SIGCHAIN disabled in -client mode");

                                /* Unset the bestchain flag. */
                                nNotifications &= ~SUBSCRIPTION::SIGCHAIN;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::UNSUBSCRIBE::SIGCHAIN: " , std::bitset<16>(nNotifications));
                            }
                            else
                            {
                                /* Unset the bestchain flag. */
                                nSubscriptions &= ~SUBSCRIPTION::SIGCHAIN;

                                /* Debug output. */
                                debug::log(3, NODE, "RESPONSE::UNSUBSCRIBED::SIGCHAIN: ", std::bitset<16>(nSubscriptions));
                            }

                            break;
                        }

                        /* Subscribe to getting event transcations. */
                        case TYPES::REGISTER:
                        {
                            /* Check for available protocol version. */
                            if(nProtocolVersion < MIN_TRITIUM_VERSION)
                                return true;

                            /* Check that node is logged in. */
                            if(!fAuthorized || hashGenesis == 0)
                                return debug::drop(NODE, "ACTION::SUBSCRIBE::REGISTER: Access Denied");

                            /* Deserialize the address for the event subscription */
                            uint256_t hashAddress;
                            ssPacket >> hashAddress;

                            /* Subscribe. */
                            if(INCOMING.MESSAGE == ACTION::SUBSCRIBE)
                            {
                                /* Check for client mode since this method should never be called except by a client. */
                                if(config::fClient.load())
                                    return debug::drop(NODE, "ACTION::SUBSCRIBE::REGISTER disabled in -client mode");

                                /* Check that peer hasn't already subscribed to too many addresses, for overflow protection */
                                if(setSubscriptions.size() >= 10000)
                                    return debug::drop(NODE, "ACTION::SUBSCRIBE::REGISTER exceeded max subscriptions");

                                /* Check for our transfer event. */
                                if(!LLD::Ledger->HasEvent(hashAddress, 0))
                                    return debug::drop(NODE, "ACTION::SUBSCRIBE::REGISTER register is not a valid tokenized asset");

                                /* Add the address to the notifications vector for this peer */
                                setSubscriptions.insert(hashAddress);

                                /* Set the subscription flag. */
                                nNotifications |= SUBSCRIPTION::REGISTER;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::SUBSCRIBE::REGISTER: ", hashAddress.ToString());
                            }
                            else if(INCOMING.MESSAGE == ACTION::UNSUBSCRIBE)
                            {
                                /* Check for client mode since this method should never be called except by a client. */
                                if(config::fClient.load())
                                    return debug::drop(NODE, "ACTION::UNSUBSCRIBE::REGISTER disabled in -client mode");

                                /* Remove the address from the notifications vector for this peer */
                                setSubscriptions.erase(hashAddress);

                                /* Unset the subscription flag. */
                                nNotifications &= ~SUBSCRIPTION::REGISTER;

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::UNSUBSCRIBE::REGISTER: " , hashAddress.ToString());
                            }
                            else
                            {
                                /* Unset the bestchain flag. */
                                nSubscriptions &= ~SUBSCRIPTION::REGISTER;

                                /* Debug output. */
                                debug::log(3, NODE, "RESPONSE::UNSUBSCRIBED::REGISTER: ", hashAddress.ToString());
                            }

                            break;
                        }

                        /* Catch unsupported types. */
                        default:
                        {
                            /* Give score for bad types. */
                            if(fDDOS.load())
                                DDOS->rSCORE += 50;
                        }
                    }
                }

                /* Pair requested tip fields from one snapshot, including refreshes. */
                if(nTipNotifications != 0)
                {
                    const auto best = TAO::Ledger::ChainState::tStateBest.load();
                    DataStream ssNotify(SER_NETWORK, PROTOCOL_VERSION);
                    if(nTipNotifications & SUBSCRIPTION::BESTCHAIN)
                        ssNotify << uint8_t(TYPES::BESTCHAIN) << best.GetHash();
                    if(nTipNotifications & SUBSCRIPTION::BESTHEIGHT)
                        ssNotify << uint8_t(TYPES::BESTHEIGHT) << best.nHeight;
                    WritePacket(NewMessage(ACTION::NOTIFY, ssNotify));
                }

                /* Let node know it unsubscribed successfully. */
                if(INCOMING.MESSAGE == ACTION::UNSUBSCRIBE)
                    WritePacket(NewMessage(RESPONSE::UNSUBSCRIBED, ssPacket));

                break;
            }


            /* Handle for list command. */
            case ACTION::LIST:
            {
                /* Check for client mode since this method should never be called except by a client. */
                if(config::fClient.load())
                    return true; //gracefully ignore these for now since there is no current way for remote nodes to know we are in client mode

                /* This value helps us just modify it here rather than pasting through the code. */
                const uint32_t nBatchLimit =
                    config::GetArg("-batchlimit", 2500);

                /* Track the number of blocks left to send in this response. */
                int32_t nBlockBudget = static_cast<int32_t>(nBatchLimit);

                /* Transaction/inventory reads can still use the configured batch size. */
                const uint32_t nInventoryBatchSize = nBatchLimit;

                /* Get the next type in stream. */
                uint8_t nType = 0;
                ssPacket >> nType;

                /* Check for legacy or transactions specifiers. */
                uint8_t nSpecifier = 0;
                if(nType == SPECIFIER::LEGACY || nType == SPECIFIER::TRANSACTIONS
                || nType == SPECIFIER::SYNC   || nType == SPECIFIER::CLIENT)
                {
                    /* Set specifiers. */
                    nSpecifier = nType;

                    /* Go to next type in stream. */
                    ssPacket >> nType;
                }

                /* Switch based on codes. */
                switch(nType)
                {
                    /* Standard type for a block. */
                    case TYPES::BLOCK:
                    {
                        /* Get the index of block. */
                        uint1024_t hashStart;

                        /* Get the object type. */
                        uint8_t nObject = 0;
                        ssPacket >> nObject;

                        /* Switch based on object. */
                        switch(nObject)
                        {
                            /* Check for start from uint1024 type. */
                            case TYPES::UINT1024_T:
                            {
                                /* Deserialize start. */
                                ssPacket >> hashStart;

                                break;
                            }

                            /* Check for start from a locator. */
                            case TYPES::LOCATOR:
                            {
                                /* Deserialize locator. */
                                TAO::Ledger::Locator locator;
                                ssPacket >> locator;

                                /* Check locator size. */
                                uint32_t nSize = locator.vHave.size();
                                if(nSize > 30)
                                    return debug::drop(NODE, "locator size ", nSize, " is too large");

                                /* Find common ancestor block. */
                                for(uint32_t n = 0; n < locator.vHave.size(); ++n)
                                {
                                    /* Get a reference of our current locator. */
                                    const uint1024_t& tHave = locator.vHave[n];

                                    /* Check the database for the ancestor block. */
                                    if(LLD::Ledger->HasBlock(tHave))
                                    {
                                        /* Grab the block that's found. */
                                        TAO::Ledger::BlockState state;
                                        if(!LLD::Ledger->ReadBlock(tHave, state))
                                            return debug::drop(NODE, "failed to read locator block");

                                        /* Check for being in main chain. */
                                        if(!state.IsInMainChain())
                                            continue;

                                        hashStart = state.GetHash();
                                        break;
                                    }
                                }

                                /* Debug output. */
                                if(config::nVerbose >= 3)
                                    debug::log(3, NODE, "ACTION::LIST: Locator ", hashStart.SubString(), " found");

                                /* Add DDOS filtering here. */
                                if(DDOS)
                                    DDOS->rSCORE += locator.vHave.size();

                                break;
                            }

                            default:
                                return debug::drop(NODE, "malformed starting index");
                        }


                        /* Get the ending hash. */
                        uint1024_t hashStop;
                        ssPacket >> hashStop;

                        /* Replace stop with best chain if value is 0. */
                        if(hashStop == 0)
                            hashStop = TAO::Ledger::ChainState::hashBestChain.load();

                        /* Keep track of the last state. */
                        TAO::Ledger::BlockState stateLast;
                        if(!LLD::Ledger->ReadBlock(hashStart, stateLast))
                            return debug::drop(NODE, "failed to read starting block");

                        /* Reading starting hash based on previous block except genesis. */
                        if(hashStart != TAO::Ledger::ChainState::Genesis())
                            stateLast = stateLast.Prev();

                        /* Track our sequential block index to issue the next batch. */
                        uint1024_t hashLastRead = stateLast.GetHash();

                        /* Do a sequential read to obtain the list at our set limit. */
                        std::vector<TAO::Ledger::BlockState> vStates;

                        while(!fBufferFull.load() && nBlockBudget > 0 && hashStart != hashStop)
                        {
                            const auto nNextBlockBatchSize = static_cast<uint32_t>(
                                std::min<int32_t>(nBlockBudget, static_cast<int32_t>(nBatchLimit)));

                            if(!LLD::Ledger->BatchRead(hashLastRead, "block", vStates, nNextBlockBatchSize, true))
                                break;

                            /* Loop through all available states. */
                            for(auto& state : vStates)
                            {
                                /* Keep this iterating so we can track our sequential reads. */
                                hashLastRead = state.GetHash();

                                /* Check if in main chain. */
                                if(!state.IsInMainChain())
                                    continue;

                                /* Check for matching hashes. */
                                if(state.hashPrevBlock != stateLast.GetHash())
                                {
                                    /* Read the correct block from next index. */
                                    if(!LLD::Ledger->ReadBlock(stateLast.hashNextBlock, state))
                                        break;

                                    /* Update hashLastRead. */
                                    hashLastRead = state.GetHash();
                                }

                                /* Handle for special sync block type specifier. */
                                if(nSpecifier == SPECIFIER::SYNC)
                                {
                                    /* Hande our experimental sequential sync code. */
                                    if(config::GetBoolArg("-sequentialsync", false)) //set this default to false now
                                    {
                                        /* Build the sync block from state. */
                                        TAO::Ledger::SyncBlock block =
                                            TAO::Ledger::SyncBlock(state, false);

                                        /* Loop through transactions in state block. */
                                        for(const auto& proof : state.vtx)
                                        {
                                            /* Switch for type. */
                                            switch(proof.first)
                                            {
                                                /* Check for tritium. */
                                                case TAO::Ledger::TRANSACTION::TRITIUM:
                                                {
                                                    auto itTritium = mapTritium.find(proof.second);
                                                    if(itTritium == mapTritium.end())
                                                    {
                                                        /* Read the next batch of inventory. */
                                                        std::vector<TAO::Ledger::Transaction> vList;
                                                        if(LLD::Ledger->BatchRead(proof.second, "tx", vList, nInventoryBatchSize, false))
                                                        {
                                                            /* Add all of our values to a map. */
                                                            for(auto& tBatch : vList)
                                                                mapTritium.emplace(tBatch.GetHash(), std::move(tBatch));

                                                            //debug::notice("Read ", vList.size(), " entries (", mapTritium.size(), ")");
                                                        }

                                                        itTritium = mapTritium.find(proof.second);
                                                    }

                                                    /* Check that we found it in batch. */
                                                    if(itTritium == mapTritium.end())
                                                    {
                                                        /* Make sure we have the transaction. */
                                                        TAO::Ledger::Transaction tMissing;
                                                        if(LLD::Ledger->ReadTx(proof.second, tMissing))
                                                        {
                                                            /* Build our transaction serialization stream. */
                                                            DataStream ssData(SER_DISK, LLD::DATABASE_VERSION);
                                                            ssData << tMissing;

                                                            /* Push this to our new sync block. */
                                                            block.vtx.push_back(std::make_pair(proof.first, ssData.Bytes()));

                                                            debug::warning(FUNCTION, "read for ", proof.second.SubString());
                                                        }
                                                    }
                                                    else
                                                    {
                                                        /* Build our transaction serialization stream. */
                                                        DataStream ssData(SER_DISK, LLD::DATABASE_VERSION);
                                                        ssData << itTritium->second;

                                                        /* Push this to our new sync block. */
                                                        block.vtx.push_back(std::make_pair(proof.first, ssData.Bytes()));

                                                        /* Delete processed transaction from memory. */
                                                        mapTritium.erase(itTritium);
                                                    }

                                                    break;
                                                }

                                                /* Check for legacy. */
                                                case TAO::Ledger::TRANSACTION::LEGACY:
                                                {
                                                    auto itLegacy = mapLegacy.find(proof.second);
                                                    if(itLegacy == mapLegacy.end())
                                                    {
                                                        /* Read the next batch of inventory. */
                                                        std::vector<Legacy::Transaction> vList;
                                                        if(LLD::Legacy->BatchRead(std::make_pair(std::string("tx"), proof.second), "tx", vList, nInventoryBatchSize, false))
                                                        {
                                                            /* Add all of our values to a map. */
                                                            for(auto& tBatch : vList)
                                                                mapLegacy.emplace(tBatch.GetHash(), std::move(tBatch));

                                                            //debug::notice("Read ", vList.size(), " entries (", mapLegacy.size(), ")");
                                                        }

                                                        itLegacy = mapLegacy.find(proof.second);
                                                    }

                                                    /* Check that we found it in batch. */
                                                    if(itLegacy == mapLegacy.end())
                                                    {
                                                        /* Make sure we have the transaction. */
                                                        Legacy::Transaction tMissing;
                                                        if(LLD::Legacy->ReadTx(proof.second, tMissing))
                                                        {
                                                            /* Build our transaction serialization stream. */
                                                            DataStream ssData(SER_DISK, LLD::DATABASE_VERSION);
                                                            ssData << tMissing;

                                                            /* Push this to our new sync block. */
                                                            block.vtx.push_back(std::make_pair(proof.first, ssData.Bytes()));

                                                            debug::warning(FUNCTION, mapLegacy.size(), " read for ", proof.second.SubString());
                                                        }
                                                    }
                                                    else
                                                    {
                                                        /* Build our transaction serialization stream. */
                                                        DataStream ssData(SER_DISK, LLD::DATABASE_VERSION);
                                                        ssData << itLegacy->second;

                                                        /* Push this to our new sync block. */
                                                        block.vtx.push_back(std::make_pair(proof.first, ssData.Bytes()));

                                                        /* Delete processed transaction from memory. */
                                                        mapLegacy.erase(itLegacy);
                                                    }
                                                }

                                                break;
                                            }
                                        }

                                        /* Push message in response. */
                                        PushMessage(TYPES::BLOCK, uint8_t(SPECIFIER::SYNC), block);
                                    }
                                    else
                                    {
                                        /* Push message in response. */
                                        PushMessage(TYPES::BLOCK, uint8_t(SPECIFIER::SYNC), TAO::Ledger::SyncBlock(state, true));
                                    }
                                }

                                /* Push the block to our connection buffer. */
                                else
                                    PushBlock(nSpecifier, state);

                                /* Update start every iteration. */
                                stateLast = state;
                                hashStart = hashLastRead;

                                /* Check for stop hash. */
                                if(--nBlockBudget <= 0 || hashStart == hashStop || fBufferFull.load()) //1MB limit
                                {
                                    /* Regular debug for normal limits */
                                    if(config::nVerbose >= 3)
                                    {
                                        /* Special message for full write buffers. */
                                        if(fBufferFull.load())
                                            debug::log(3, FUNCTION, "Buffer is FULL ", Buffered(), " bytes");

                                        debug::log(3, FUNCTION, "Block budget ", nBlockBudget, " Reached ", hashStart.SubString(), " == ", hashStop.SubString());
                                    }

                                    break;
                                }
                            }
                        }

                        /* Check for last subscription. */
                        if(nNotifications & SUBSCRIPTION::LASTINDEX)
                        {
                            /* hashStart is the hash of the last block successfully read/sent in this batch.
                             * When fBufferFull fires the buffer was already written but back-pressure means
                             * we can't send more right now; hashStart is still the correct last-sent hash.
                             * Previously the code used stateLast.hashPrevBlock when fBufferFull was true,
                             * which sent the hash one block *behind* the last sent block, causing the peer
                             * to re-request that block every cycle (degrading batch sync to ~1 block/cycle).
                             * Always use hashStart so the peer correctly requests only new blocks next time. */
                            if(fBufferFull.load())
                                debug::log(1, FUNCTION, "batch cut short by buffer pressure (",
                                    Buffered(), " bytes buffered); LASTINDEX set to ", hashStart.SubString());

                            PushMessage(ACTION::NOTIFY, uint8_t(TYPES::LASTINDEX), uint8_t(TYPES::BLOCK), hashStart);
                        }

                        break;
                    }


                    /* Standard type for a block. */
                    case TYPES::MEMPOOL:
                    {
                        /* Get a list of transactions from mempool. */
                        std::vector<uint512_t> vHashes;

                        /* List tritium transactions if legacy isn't specified. */
                        if(nSpecifier != SPECIFIER::LEGACY)
                        {
                            if(TAO::Ledger::mempool.List(vHashes, std::numeric_limits<uint32_t>::max(), false))
                            {
                                /* Loop through the available hashes. */
                                for(const auto& hash : vHashes)
                                {
                                    /* Get the transaction from memory pool. */
                                    TAO::Ledger::Transaction tx;
                                    if(!TAO::Ledger::mempool.Get(hash, tx))
                                        break; //we don't want to add more dependants if this fails

                                    /* Push the transaction. */
                                    PushMessage(TYPES::TRANSACTION, uint8_t(SPECIFIER::TRITIUM), tx);
                                }
                            }
                        }

                        /* Get a list of legacy transactions from pool. */
                        vHashes.clear();
                        if(TAO::Ledger::mempool.List(vHashes, std::numeric_limits<uint32_t>::max(), true))
                        {
                            /* Loop through the available hashes. */
                            for(const auto& hash : vHashes)
                            {
                                /* Get the transaction from memory pool. */
                                Legacy::Transaction tx;
                                if(!TAO::Ledger::mempool.Get(hash, tx))
                                    break; //we don't want to add more dependants if this fails

                                /* Push the transaction. */
                                PushMessage(TYPES::TRANSACTION, uint8_t(SPECIFIER::LEGACY), tx);
                            }
                        }

                        break;
                    }


                    /* Standard type for a sigchain listing. */
                    case TYPES::SIGCHAIN:
                    {
                        /* Check for available protocol version. */
                        if(nProtocolVersion < MIN_TRITIUM_VERSION)
                            return true;

                        /* Get the sigchain-id. */
                        uint256_t hashSigchain;
                        ssPacket >> hashSigchain;

                        /* Get the txid to list from */
                        uint512_t hashStart;
                        ssPacket >> hashStart;

                        /* Get the last event */
                        int32_t nLimits = ACTION::LIST_NOTIFICATIONS_MAX_ITEMS + 1;
                        debug::log(1, NODE, "ACTION::LIST: SIGCHAIN for ", hashSigchain.SubString());

                        /* Check for empty hash stop. */
                        uint512_t hashThis;
                        if(!LLD::Ledger->ReadLast(hashSigchain, hashThis, TAO::Ledger::FLAGS::MEMPOOL))
                            break;

                        /* Read sigchain entries. */
                        std::vector<uint512_t> vHashes;
                        while(!config::fShutdown.load())
                        {
                            /* Read from disk. */
                            TAO::Ledger::Transaction tx;
                            if(!LLD::Ledger->ReadTx(hashThis, tx, TAO::Ledger::FLAGS::MEMPOOL))
                                break;

                            /* Check for genesis. */
                            if(hashStart == hashThis)
                                break;

                            /* Track our list of hashes without filling up our memory. */
                            vHashes.push_back(hashThis);

                            /* Check for genesis. */
                            if(hashStart == hashThis || tx.IsFirst())
                                break;

                            hashThis = tx.hashPrevTx;
                        }

                        /* Reverse container to message forward. */
                        for(auto hash = vHashes.rbegin(); hash != vHashes.rend() && --nLimits > 0; ++hash)
                        {
                            /* Read from disk. */
                            TAO::Ledger::Transaction tx;
                            if(!LLD::Ledger->ReadTx((*hash), tx, TAO::Ledger::FLAGS::MEMPOOL))
                                break;

                            /* Build a markle transaction. */
                            TAO::Ledger::MerkleTx merkle = TAO::Ledger::MerkleTx(tx);

                            /* Build the merkle branch if the tx has been confirmed (i.e. it is not in the mempool) */
                            if(!TAO::Ledger::mempool.Has(*hash))
                                merkle.BuildMerkleBranch();

                            PushMessage(TYPES::MERKLE, uint8_t(SPECIFIER::TRITIUM), merkle);
                        }

                        break;
                    }


                    /* Standard type for a sigchain listing. */
                    case TYPES::NOTIFICATION:
                    {
                        /* Check for available protocol version. */
                        if(nProtocolVersion < MIN_TRITIUM_VERSION)
                            return true;

                        /* Get the sigchain-id. */
                        uint256_t hashSigchain;
                        ssPacket >> hashSigchain;

                        /* Get the txid to list from */
                        uint32_t nSequence;
                        ssPacket >> nSequence;

                        /* Get the last event */
                        debug::log(1, NODE, "ACTION::LIST: ", (nSpecifier == SPECIFIER::LEGACY) ? "LEGACY " : "", "NOTIFICATION from ", nSequence, " for ", hashSigchain.SubString());

                        /* Check for legacy. */
                        int32_t nLimits = ACTION::LIST_NOTIFICATIONS_MAX_ITEMS + 1;
                        if(nSpecifier == SPECIFIER::LEGACY)
                        {
                            /* Build our list of events. */
                            std::vector<Legacy::MerkleTx> vtx;

                            /* Look back through all events to find those that are not yet processed. */
                            Legacy::Transaction tx;
                            while(--nLimits > 0 && LLD::Legacy->ReadEvent(hashSigchain, nSequence++, tx))
                            {
                                /* Build a markle transaction. */
                                Legacy::MerkleTx merkle = Legacy::MerkleTx(tx);
                                merkle.BuildMerkleBranch();

                                /* Insert into container. */
                                vtx.push_back(merkle);

                                /* We want to limit our batch size. */
                                if(vtx.size() >= ACTION::LIST_NOTIFICATIONS_MAX_ITEMS)
                                    break;
                            }

                            /* Reverse container to message forward. */
                            for(auto tx = vtx.begin(); tx != vtx.end(); ++tx)
                                PushMessage(TYPES::MERKLE, uint8_t(SPECIFIER::LEGACY), (*tx));
                        }
                        else
                        {
                            /* Build our list of events. */
                            std::vector<TAO::Ledger::MerkleTx> vtx;

                            /* Look back through all events to find those that are not yet processed. */
                            TAO::Ledger::Transaction tx;
                            while(--nLimits > 0 && LLD::Ledger->ReadEvent(hashSigchain, nSequence++, tx))
                            {
                                /* Build a markle transaction. */
                                TAO::Ledger::MerkleTx merkle = TAO::Ledger::MerkleTx(tx);
                                merkle.BuildMerkleBranch();

                                /* Insert into container. */
                                vtx.push_back(merkle);

                                /* We want to limit our batch size. */
                                if(vtx.size() >= ACTION::LIST_NOTIFICATIONS_MAX_ITEMS)
                                    break;
                            }

                            /* Reverse container to message forward. */
                            for(auto tx = vtx.begin(); tx != vtx.end(); ++tx)
                                PushMessage(TYPES::MERKLE, uint8_t(SPECIFIER::DEPENDANT), (*tx));
                        }

                        break;
                    }


                    /* Catch malformed notify binary streams. */
                    default:
                        return debug::drop(NODE, "ACTION::LIST malformed binary stream");
                }

                if(nTriggerNonce != 0 && !PushMessage(RESPONSE::COMPLETED, std::exchange(nTriggerNonce, 0)))
                    return debug::drop(NODE, "could not queue LIST completion");

                break;
            }


            /* Handle for get command. */
            case ACTION::GET:
            {
                /* Set our max items we can get to 100 per packet. */
                uint32_t nLimits = 0;
                while(!ssPacket.End())
                {
                    /* We want to drop this connection if exceeding our limits for now. */
                    if(++nLimits > ACTION::GET_MAX_ITEMS)
                        return debug::drop(NODE, "ACTION::GET_MAX_ITEMS reached ", VARIABLE(nLimits));

                    /* Get the next type in stream. */
                    uint8_t nType = 0;
                    ssPacket >> nType;

                    /* Check for legacy or transactions specifiers. */
                    bool fLegacy = false, fTransactions = false, fClient = false;
                    if(nType == SPECIFIER::LEGACY || nType == SPECIFIER::TRANSACTIONS || nType == SPECIFIER::CLIENT)
                    {
                        /* Set specifiers. */
                        fLegacy       = (nType == SPECIFIER::LEGACY);
                        fTransactions = (nType == SPECIFIER::TRANSACTIONS);
                        fClient       = (nType == SPECIFIER::CLIENT);

                        /* Go to next type in stream. */
                        ssPacket >> nType;
                    }

                    /* Switch based on codes. */
                    switch(nType)
                    {
                        /* Standard type for a block. */
                        case TYPES::BLOCK:
                        {
                            /* Check for valid specifier. */
                            if(fLegacy)
                                return debug::drop(NODE, "ACTION::GET: invalid specifier for TYPES::BLOCK");

                            /* Check for client mode since this method should never be called except by a client. */
                            if(config::fClient.load())
                                return debug::drop(NODE, "ACTION::GET::BLOCK disabled in -client mode");

                            /* Get the index of block. */
                            uint1024_t hashBlock;
                            ssPacket >> hashBlock;

                            /* ── RATE LIMITING (before any LLD I/O) ──────────────────────
                             * CRITICAL FIX: All rate-limit checks now fire BEFORE ReadBlock()
                             * so that no disk I/O / SECTOR_MUTEX contention occurs when we are
                             * over budget.  Previously the limiters ran AFTER ReadBlock() — the
                             * I/O had already consumed shared LLD::Ledger SECTOR_MUTEX time by
                             * the time the throttle was consulted, making it ineffective at
                             * protecting mining template creation from P2P block-serving floods. */

                            /* Add DDOS filtering first (cheap atomic increment). */
                            if(DDOS)
                                DDOS->rSCORE += 50;

                            /* Per-connection GET::BLOCK rate limiting.
                             * Reset the rolling window if expired, then check whether
                             * this connection has exceeded the per-window block limit.
                             * If so, log once and skip the remaining items in this packet
                             * to protect block validation and mining push notification paths. */
                            m_getTracker.MaybeResetWindow();
                            {
                                const uint32_t nMaxBlocks = static_cast<uint32_t>(
                                    config::GetArg(std::string("-maxgetblocks"),
                                        static_cast<int64_t>(GetRequestRateTracker::DEFAULT_MAX_GET_BLOCKS)));

                                if(m_getTracker.ShouldThrottleBlock(nMaxBlocks))
                                {
                                    debug::log(2, NODE, "ACTION::GET::BLOCK throttled — peer ",
                                               GetAddress().ToStringIP(), " exceeded ",
                                               nMaxBlocks,
                                               " block requests/", GetRequestRateTracker::WINDOW_SECONDS, "s window");
                                    break;
                                }
                            }

                            /* Global aggregate rate limiter — protects shared LLD I/O for mining.
                             * Applies after the per-connection guard: even if each peer is within
                             * its individual budget, the combined aggregate can monopolise
                             * LLD::Ledger, starving mining template creation (new_block()).
                             * Cap configurable via -maxglobalgetblocks (default 100/s). */
                            {
                                const uint32_t nGlobalMax = static_cast<uint32_t>(
                                    config::GetArg(std::string("-maxglobalgetblocks"),
                                        static_cast<int64_t>(GlobalGetBlockLimiter::DEFAULT_MAX_GLOBAL_GET_BLOCKS_PER_SEC)));

                                if(GlobalGetBlockLimiter::ShouldThrottle(nGlobalMax))
                                {
                                    debug::log(1, NODE, "ACTION::GET::BLOCK global throttle — aggregate P2P block serving rate exceeded (",
                                               nGlobalMax, "/s cap)");
                                    std::this_thread::yield();
                                    break;
                                }

                                /* Record BEFORE the I/O so the counter accurately reflects
                                 * requests that will consume SECTOR_MUTEX time. */
                                GlobalGetBlockLimiter::RecordServed();
                            }

                            /* ── LLD I/O (only if under rate limits) ─────────────────────
                             * Now safe to touch disk: both per-connection and global caps
                             * passed, so this read won't starve mining template creation. */

                            /* Check the database for the block. */
                            TAO::Ledger::BlockState state;
                            if(LLD::Ledger->ReadBlock(hashBlock, state))
                            {
                                /* Push legacy blocks for less than version 7. */
                                if(state.nVersion < 7)
                                {
                                    /* Check for bad client requests. */
                                    if(fClient)
                                        return debug::drop(NODE, "ACTION::GET: CLIENT specifier disabled for legacy blocks");

                                    /* Build legacy block from state. */
                                    Legacy::LegacyBlock block(state);

                                    /* Push block as response. */
                                    PushMessage(TYPES::BLOCK, uint8_t(SPECIFIER::LEGACY), block);
                                }
                                else
                                {
                                    /* Handle for client blocks. */
                                    if(fClient)
                                    {
                                        /* Build the client block and send off. */
                                        TAO::Ledger::ClientBlock block(state);

                                        /* Push the new client block. */
                                        PushMessage(TYPES::BLOCK, uint8_t(SPECIFIER::CLIENT), block);

                                        /* Debug output. */
                                        debug::log(3, NODE, "ACTION::GET: CLIENT::BLOCK ", hashBlock.SubString());

                                        break;
                                    }

                                    /* Build tritium block from state. */
                                    TAO::Ledger::TritiumBlock block(state);

                                    /* Check for transactions. */
                                    if(fTransactions)
                                    {
                                        /* Loop through transactions. */
                                        for(const auto& proof : block.vtx)
                                        {
                                            /* Basic checks for legacy transactions. */
                                            if(proof.first == TAO::Ledger::TRANSACTION::LEGACY)
                                            {
                                                /* Check the memory pool. */
                                                Legacy::Transaction tx;
                                                if(!LLD::Legacy->ReadTx(proof.second, tx, TAO::Ledger::FLAGS::MEMPOOL))
                                                    continue;

                                                /* We want to iterate our DDOS values here. */
                                                if(DDOS && fDDOS.load())
                                                    DDOS->rSCORE += 1;

                                                /* Push message of transaction. */
                                                PushMessage(TYPES::TRANSACTION, uint8_t(SPECIFIER::LEGACY), tx);
                                            }

                                            /* Basic checks for tritium transactions. */
                                            else if(proof.first == TAO::Ledger::TRANSACTION::TRITIUM)
                                            {
                                                /* Check the memory pool. */
                                                TAO::Ledger::Transaction tx;
                                                if(!LLD::Ledger->ReadTx(proof.second, tx, TAO::Ledger::FLAGS::MEMPOOL))
                                                    continue;

                                                /* We want to iterate our DDOS values here. */
                                                if(DDOS && fDDOS.load())
                                                    DDOS->rSCORE += 1;

                                                /* Push message of transaction. */
                                                PushMessage(TYPES::TRANSACTION, uint8_t(SPECIFIER::TRITIUM), tx);
                                            }
                                        }
                                    }

                                    /* Push block as response. */
                                    PushMessage(TYPES::BLOCK, uint8_t(SPECIFIER::TRITIUM), block);
                                }
                            }

                            /* Debug output. */
                            debug::log(3, NODE, "ACTION::GET: BLOCK ", hashBlock.SubString());

                            /* Per-second yield scoring (post-I/O, for fairness). */
                            if(m_getTracker.RecordGetBlock(
                                static_cast<uint32_t>(config::GetArg(std::string("-getyieldthreshold"),
                                    static_cast<int64_t>(GetRequestRateTracker::DEFAULT_YIELD_SCORE)))))
                                std::this_thread::yield();

                            break;
                        }

                        /* Standard type for a transaction. */
                        case TYPES::TRANSACTION:
                        {
                            /* Check for valid specifier. */
                            if(fTransactions || fClient)
                                return debug::drop(NODE, "ACTION::GET::TRANSACTION: invalid specifier for TYPES::TRANSACTION");

                            /* Get the index of transaction. */
                            uint512_t hashTx;
                            ssPacket >> hashTx;

                            /* Check for legacy. */
                            if(fLegacy)
                            {
                                /* Check legacy database. */
                                Legacy::Transaction tx;
                                if(LLD::Legacy->ReadTx(hashTx, tx, TAO::Ledger::FLAGS::MEMPOOL))
                                    PushMessage(TYPES::TRANSACTION, uint8_t(SPECIFIER::LEGACY), tx);
                            }
                            else
                            {
                                /* Check ledger database. */
                                TAO::Ledger::Transaction tx;
                                if(LLD::Ledger->ReadTx(hashTx, tx, TAO::Ledger::FLAGS::MEMPOOL))
                                {
                                    /* Check if producer is being asked for, and send block instead. */
                                    if(tx.IsCoinBase() || tx.IsCoinStake() || tx.IsHybrid())
                                    {
                                        /* Read the block from disk. */
                                        TAO::Ledger::BlockState tBlockState;
                                        if(!LLD::Ledger->ReadBlock(hashTx, tBlockState))
                                        {
                                            debug::notice(NODE, " couldn't read block from producer ", hashTx.SubString());
                                            break;
                                        }

                                        /* Push block as response. */
                                        TAO::Ledger::TritiumBlock block(tBlockState);
                                        PushMessage(TYPES::BLOCK, uint8_t(SPECIFIER::TRITIUM), block);

                                        /* Add DDOS filtering here. */
                                        if(DDOS)
                                            DDOS->rSCORE += 50;
                                    }
                                    else
                                        PushMessage(TYPES::TRANSACTION, uint8_t(SPECIFIER::TRITIUM), tx);
                                }
                            }

                            /* Debug output. */
                            debug::log(3, NODE, "ACTION::GET: TRANSACTION ", hashTx.SubString());

                            /* Add DDOS filtering here. */
                            if(DDOS)
                                DDOS->rSCORE += 15;

                            /* Per-connection GET::TRANSACTION rate limiting.
                             * Mirror of the BLOCK guard above: resets window when expired,
                             * then checks whether the per-window transaction limit has been
                             * reached.  Yields the CPU when the per-second score threshold
                             * is exceeded so the mining notification path gets CPU time. */
                            m_getTracker.MaybeResetWindow();
                            {
                                const uint32_t nMaxTx = static_cast<uint32_t>(
                                    config::GetArg(std::string("-maxgettx"),
                                        static_cast<int64_t>(GetRequestRateTracker::DEFAULT_MAX_GET_TX)));

                                if(m_getTracker.ShouldThrottleTx(nMaxTx))
                                {
                                    debug::log(2, NODE, "ACTION::GET::TRANSACTION throttled — peer ",
                                               GetAddress().ToStringIP(), " exceeded ",
                                               nMaxTx,
                                               " tx requests/", GetRequestRateTracker::WINDOW_SECONDS, "s window");
                                    break;
                                }
                            }
                            if(m_getTracker.RecordGetTx(
                                static_cast<uint32_t>(config::GetArg(std::string("-getyieldthreshold"),
                                    static_cast<int64_t>(GetRequestRateTracker::DEFAULT_YIELD_SCORE)))))
                                std::this_thread::yield();

                            break;
                        }


                        /* Standard type for a merkle transaction. */
                        case TYPES::MERKLE:
                        {
                            /* Check for available protocol version. */
                            if(nProtocolVersion < MIN_TRITIUM_VERSION)
                                return true;

                            /* Check for valid specifier. */
                            if(fTransactions || fClient)
                                return debug::drop(NODE, "ACTION::GET::MERKLE: invalid specifier for TYPES::MERKLE");

                            /* Get the index of transaction. */
                            uint512_t hashTx;
                            ssPacket >> hashTx;

                            /* Check for legacy. */
                            if(fLegacy)
                            {
                                /* Check legacy database. */
                                Legacy::Transaction tx;
                                if(LLD::Legacy->ReadTx(hashTx, tx, TAO::Ledger::FLAGS::MEMPOOL))
                                {
                                    /* Build a markle transaction. */
                                    Legacy::MerkleTx merkle = Legacy::MerkleTx(tx);

                                    /* Build the merkle branch if the tx has been confirmed (i.e. it is not in the mempool) */
                                    if(LLD::Ledger->HasIndex(hashTx))
                                        merkle.BuildMerkleBranch();

                                    /* Check for dependant specifier. */
                                    PushMessage(TYPES::MERKLE, uint8_t(SPECIFIER::LEGACY), merkle);

                                    /* Debug output. */
                                    debug::log(3, NODE, "ACTION::GET::LEGACY: MERKLE TRANSACTION ", hashTx.SubString());
                                }
                            }
                            else
                            {
                                /* Check ledger database. */
                                TAO::Ledger::Transaction tx;
                                if(LLD::Ledger->ReadTx(hashTx, tx, TAO::Ledger::FLAGS::MEMPOOL))
                                {
                                    /* Build a markle transaction. */
                                    TAO::Ledger::MerkleTx merkle = TAO::Ledger::MerkleTx(tx);

                                    /* Build the merkle branch if the tx has been confirmed (i.e. it is not in the mempool) */
                                    if(LLD::Ledger->HasIndex(hashTx))
                                        merkle.BuildMerkleBranch();

                                    /* Check for dependant specifier. */
                                    PushMessage(TYPES::MERKLE, uint8_t(SPECIFIER::TRITIUM), merkle);
                                }

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::GET: MERKLE TRANSACTION ", hashTx.SubString());
                            }

                            break;
                        }

                        /* Catch malformed notify binary streams. */
                        default:
                            return debug::drop(NODE, "ACTION::GET malformed binary stream");
                    }
                }

                if(nTriggerNonce != 0 && !PushMessage(RESPONSE::COMPLETED, std::exchange(nTriggerNonce, 0)))
                    return debug::drop(NODE, "could not queue GET completion");

                break;
            }


            /* Handle for notify command. */
            case ACTION::NOTIFY:
            {
                /* Create response data stream. */
                DataStream ssResponse(SER_NETWORK, PROTOCOL_VERSION);

                /* Block hashes appended to ssResponse for an ACTION::GET.
                 * They are queued only if WritePacket succeeds below. */
                std::set<uint1024_t> setBlockInventoryGets;

                /* Foreign BESTCHAIN tips seen in this NOTIFY.  Recovery is
                 * deferred until after WritePacket(ssResponse) so the near-tip
                 * handler can avoid sending a duplicate GET. */
                std::vector<std::pair<uint1024_t, uint32_t>> vPendingBestChainRecovery;
                size_t nPendingHeightStart = 0;
                bool fBestChainObserved = false;
                bool fBestHeightObserved = false;
                bool fInventoryGetQueued = false;
                size_t nInventoryOverflow = 0;

                struct InventoryRollback
                {
                    TritiumNode* peer;
                    const std::set<uint1024_t>& hashes;
                    const bool& queued;
                    size_t& overflow;
                    ~InventoryRollback()
                    {
                        if(!queued)
                            for(const auto& hash : hashes)
                            {
                                blockInventoryRequests.Remove(hash, peer, true);
                                if(!blockInventoryRequests.Defer(hash, peer))
                                    ++overflow;
                            }
                        if(overflow)
                            debug::log(2, "block inventory overflow; retained queued inventory, dropped ",
                                overflow, " new announcements");
                    }
                } inventoryRollback{this, setBlockInventoryGets, fInventoryGetQueued, nInventoryOverflow};

                /* Set our max limits to 100 notifications per packet. */
                uint32_t nLimits = 0;
                while(!ssPacket.End())
                {
                    /* We want to drop this connection if exceeding our limits for now. */
                    if(++nLimits > ACTION::NOTIFY_MAX_ITEMS)
                        return debug::drop(NODE, "ACTION::NOTIFY_MAX_ITEMS reached ", VARIABLE(nLimits));

                    /* Get the next type in stream. */
                    uint8_t nType = 0;
                    ssPacket >> nType;

                    /* Check for legacy or poolstake specifier. */
                    bool fLegacy = false;
                    if(nType == SPECIFIER::LEGACY)
                    {
                        /* Set specifiers. */
                        fLegacy    = (nType == SPECIFIER::LEGACY);

                        /* Go to next type in stream. */
                        ssPacket >> nType;
                    }

                    /* Switch based on codes. */
                    switch(nType)
                    {
                        /* Standard type for a block. */
                        case TYPES::BLOCK:
                        {
                            /* Check for subscription. */
                            if(!(nSubscriptions & SUBSCRIPTION::BLOCK))
                                return debug::drop(NODE, "BLOCK: unsolicited notification");

                            /* Check for legacy. */
                            if(fLegacy)
                                return debug::drop(NODE, "block notify can't have legacy specifier");

                            /* Get the index of block. */
                            uint1024_t hashBlock;
                            ssPacket >> hashBlock;

                            /* Check for client mode. */
                            if(config::fClient.load())
                            {
                                /* Check the database for the block. */
                                if(!LLD::Client->HasBlock(hashBlock)
                                && setBlockInventoryGets.insert(hashBlock).second)
                                {
                                    const auto reservation = blockInventoryRequests.Reserve(hashBlock, this);
                                    if(reservation == BlockInventoryRequests::Result::Added)
                                        ssResponse << uint8_t(SPECIFIER::CLIENT) << uint8_t(TYPES::BLOCK) << hashBlock;
                                    else
                                    {
                                        setBlockInventoryGets.erase(hashBlock);
                                        if(reservation == BlockInventoryRequests::Result::Capacity
                                        && !blockInventoryRequests.Defer(hashBlock, this))
                                            ++nInventoryOverflow;
                                    }
                                }

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::NOTIFY: CLIENT BLOCK ", hashBlock.SubString());
                            }
                            else
                            {
                                /* Check the database for the block. */
                                if(!LLD::Ledger->HasBlock(hashBlock)
                                && setBlockInventoryGets.insert(hashBlock).second)
                                {
                                    const auto reservation = blockInventoryRequests.Reserve(hashBlock, this);
                                    if(reservation == BlockInventoryRequests::Result::Added)
                                        ssResponse << uint8_t(TYPES::BLOCK) << hashBlock;
                                    else
                                    {
                                        setBlockInventoryGets.erase(hashBlock);
                                        if(reservation == BlockInventoryRequests::Result::Capacity
                                        && !blockInventoryRequests.Defer(hashBlock, this))
                                            ++nInventoryOverflow;
                                    }
                                }

                                /* Debug output. */
                                debug::log(3, NODE, "ACTION::NOTIFY: BLOCK ", hashBlock.SubString());
                            }

                            break;
                        }

                        /* Standard type for a block. */
                        case TYPES::TRANSACTION:
                        case TYPES::SIGCHAIN:
                        case TYPES::REGISTER:
                        {
                            /* Check for active subscriptions. */
                            if(nType == TYPES::TRANSACTION && !(nSubscriptions & SUBSCRIPTION::TRANSACTION))
                                return debug::drop(NODE, "ACTION::NOTIFY::TRANSACTION: unsolicited notification");

                            /* Sigchain specific validation and de-serialization. */
                            if(nType == TYPES::SIGCHAIN)
                            {
                                /* Check for available protocol version. */
                                if(nProtocolVersion < MIN_TRITIUM_VERSION)
                                    return true;

                                /* Check for subscription. */
                                if(!(nSubscriptions & SUBSCRIPTION::SIGCHAIN))
                                    return debug::drop(NODE, "ACTION::NOTIFY::SIGCHAIN: unsolicited notification");

                                /* Get the sigchain genesis. */
                                uint256_t hashSigchain;
                                ssPacket >> hashSigchain;

                                /* Check for expected genesis. */
                                const uint256_t hashSession =
                                    TAO::API::Authentication::Caller(uint256_t(TAO::API::Authentication::SESSION::DEFAULT), false);

                                /* Check this notification is for a valid logged in session. */
                                if(hashSigchain != hashSession)
                                    return debug::drop(NODE, "ACTION::NOTIFY::SIGCHAIN: unexpected genesis-id ", hashSession.SubString());
                            }

                            /* Notification validation */
                            else if(nType == TYPES::REGISTER)
                            {
                                /* Check for available protocol version. */
                                if(nProtocolVersion < MIN_TRITIUM_VERSION)
                                    return true;

                                /* Check for subscription. */
                                if(!(nSubscriptions & SUBSCRIPTION::REGISTER))
                                    return debug::drop(NODE, "ACTION::NOTIFY::REGISTER: unsolicited notification");

                                /* Check for legacy. */
                                if(fLegacy)
                                    return debug::drop(NODE, "ACTION::NOTIFY::REGISTER: cannot include legacy specifier");

                                /* Get the  address . */
                                uint256_t hashAddress;
                                ssPacket >> hashAddress;

                                /* If the address is a genesis hash, then make sure that it is for the currently logged in user */
                                if(hashAddress.GetType() == TAO::Ledger::GENESIS::UserType())
                                    return debug::drop(NODE, "ACTION::NOTIFY::REGISTER: notification cannot be genesis");
                            }

                            /* Get the index of transaction. */
                            uint512_t hashTx = 0;
                            ssPacket >> hashTx;

                            /* Handle for -client mode which deals with merkle transactions. */
                            if(nType == TYPES::SIGCHAIN && config::fClient.load())
                            {
                                /* Check ledger database. */
                                if(tInventory.Expired(hashTx, 5)) //5 second exipring cache for merkle-tx
                                {
                                    /* Debug output. */
                                    debug::log(3, NODE, "ACTION::NOTIFY: MERKLE TRANSACTION ", hashTx.SubString());

                                    /* Add legacy flag if necessary */
                                    if(fLegacy)
                                        ssResponse << uint8_t(SPECIFIER::LEGACY);

                                    /* Build our response to get transaction. */
                                    ssResponse << uint8_t(TYPES::MERKLE) << hashTx;

                                    /* Add to our cache inventory. */
                                    tInventory.Cache(hashTx);
                                }
                                else
                                    debug::log(3, NODE, "ACTION::NOTIFY: [CACHED] MERKLE TRANSACTION ", hashTx.SubString());

                                break;
                            }

                            /* Check for legacy. */
                            #ifndef DEBUG_MISSING
                            if(fLegacy)
                            {
                                /* Check legacy database. */
                                if(tInventory.Expired(hashTx, 60) && !LLD::Legacy->HasTx(hashTx, TAO::Ledger::FLAGS::MEMPOOL)) //60 second exipring cache
                                {
                                    /* Debug output. */
                                    debug::log(3, NODE, "ACTION::NOTIFY: LEGACY TRANSACTION ", hashTx.SubString());

                                    /* Build our response to get transaction. */
                                    ssResponse << uint8_t(SPECIFIER::LEGACY) << uint8_t(TYPES::TRANSACTION) << hashTx;

                                    /* Add to our cache inventory. */
                                    tInventory.Cache(hashTx);
                                }
                            }
                            else
                            {
                                /* Check ledger database. */
                                if(tInventory.Expired(hashTx, 60) && !LLD::Ledger->HasTx(hashTx, TAO::Ledger::FLAGS::MEMPOOL)) //60 second exipring cache
                                {
                                    /* Debug output. */
                                    debug::log(3, NODE, "ACTION::NOTIFY: TRITIUM TRANSACTION ", hashTx.SubString());

                                    /* Build our response to get transaction. */
                                    ssResponse << uint8_t(TYPES::TRANSACTION) << hashTx;

                                    /* Add to our cache inventory. */
                                    tInventory.Cache(hashTx);
                                }
                            }
                            #endif

                            break;
                        }

                        /* Standard type for height. */
                        case TYPES::BESTHEIGHT:
                        {
                            /* Check for subscription. */
                            if(!(nSubscriptions & SUBSCRIPTION::BESTHEIGHT))
                                return debug::drop(NODE, "BESTHEIGHT: unsolicited notification");

                            /* Check for legacy. */
                            if(fLegacy)
                                return debug::drop(NODE, "height can't have legacy specifier");

                            /* Keep track of current height. */
                            ssPacket >> nCurrentHeight;
                            fBestHeightObserved = true;

                            /* BESTCHAIN commonly precedes its BESTHEIGHT in a
                             * relay. Pair it before dispatching recovery. */
                            for(; nPendingHeightStart < vPendingBestChainRecovery.size(); ++nPendingHeightStart)
                                vPendingBestChainRecovery[nPendingHeightStart].second = nCurrentHeight;

                            /* If this is syncing node, cache this as our stopping block. */
                            if(nCurrentSession == TAO::Ledger::nSyncSession.load())
                                nSyncStop.store(nCurrentHeight);

                            TAO::Ledger::ChainState::ObservePeerHeight(this, nCurrentHeight);

                            /* Debug output. */
                            debug::log(3, NODE, "ACTION::NOTIFY: BESTHEIGHT ", nCurrentHeight);

                            break;
                        }

                        /* Standard type for a checkpoint. */
                        case TYPES::CHECKPOINT:
                        {
                            /* Check for subscription. */
                            if(!(nSubscriptions & SUBSCRIPTION::CHECKPOINT))
                                return debug::drop(NODE, "CHECKPOINT: unsolicited notification");

                            /* Check for legacy. */
                            if(fLegacy)
                                return debug::drop(NODE, "checkpoint can't have legacy specifier");

                            /* Keep track of current checkpoint. */
                            ssPacket >> hashCheckpoint;

                            /* Debug output. */
                            debug::log(3, NODE, "ACTION::NOTIFY: CHECKPOINT ", hashCheckpoint.SubString());

                            break;
                        }


                        /* Standard type for a checkpoint. */
                        case TYPES::LASTINDEX:
                        {
                            /* Check for subscription. */
                            if(!(nSubscriptions & SUBSCRIPTION::LASTINDEX))
                                return debug::drop(NODE, "ACTION::NOTIFY: LASTINDEX: unsolicited notification");

                            /* Get the data type. */
                            uint8_t nType = 0;
                            ssPacket >> nType;

                            /* Switch based on different last index values. */
                            switch(nType)
                            {
                                /* Last index for a block is always uint1024_t. */
                                case TYPES::BLOCK:
                                {
                                    /* Check for legacy. */
                                    if(fLegacy)
                                        return debug::drop(NODE, "ACTION::NOTIFY: LASTINDEX: block can't have legacy specifier");

                                    /* Keep track of current checkpoint. */
                                    uint1024_t hashLast;
                                    ssPacket >> hashLast;

                                    /* Check if is sync node. */
                                    if(nCurrentSession == TAO::Ledger::nSyncSession.load())
                                    {
                                        /* Check if we are repeating our last index. */
                                        if(hashLastIndex == hashLast)
                                        {
                                            if(++nConsecutiveLastIndex >= 3)
                                            {
                                                nConsecutiveLastIndex = 0;
                                                SwitchNode();
                                                return true;
                                            }
                                        }
                                        else
                                            nConsecutiveLastIndex = 0;

                                        /* Check for complete synchronization. */
                                        if(hashLast != hashBestChain
                                        || hashLast != TAO::Ledger::ChainState::hashBestChain.load()
                                        || !CanFinalizeSyncFromPeer(nCurrentHeight))
                                        {
                                            /* Ask for list of blocks. */
                                            PushMessage(ACTION::LIST,
                                                config::fClient.load() ? uint8_t(SPECIFIER::CLIENT) : uint8_t(SPECIFIER::SYNC),
                                                uint8_t(TYPES::BLOCK),
                                                uint8_t(TYPES::UINT1024_T),
                                                hashLast,
                                                uint1024_t(0)
                                            );
                                        }
                                    }

                                    /* Set the last index. */
                                    hashLastIndex = hashLast;

                                    /* Debug output. */
                                    debug::log(3, NODE, "ACTION::NOTIFY: LASTINDEX ", hashLast.SubString());

                                    break;
                                }
                            }

                            break;
                        }


                        /* Standard type for a checkpoint. */
                        case TYPES::BESTCHAIN:
                        {
                            /* Check for subscription. */
                            if(!(nSubscriptions & SUBSCRIPTION::BESTCHAIN))
                                return debug::drop(NODE, "BESTCHAIN: unsolicited notification");

                            /* Keep track of current checkpoint. */
                            const uint1024_t hashPreviousBest = hashBestChain;
                            ssPacket >> hashBestChain;
                            const uint1024_t hashLocalBest = TAO::Ledger::ChainState::hashBestChain.load();
                            if(hashPreviousBest != 0 && hashPreviousBest == hashLocalBest)
                                m_peerBestRetry.Resolved();
                            m_peerBestRetry.Observe(hashPreviousBest != hashBestChain);
                            if(hashBestChain == hashLocalBest)
                                m_peerBestRetry.Resolved();
                            fBestChainObserved = true;

                            /* Debug output. */
                            debug::log(3, NODE, "ACTION::NOTIFY: BESTCHAIN ", hashBestChain.SubString());

                            /* Defer foreign BESTCHAIN recovery until after
                             * WritePacket(ssResponse) below (TIP-01 / TIP-02):
                             *   - known heavier tip  → validated activation
                             *   - unknown / far tip  → throttled LIST+TRANSACTIONS
                             *                          (+ optional fanout peer)
                             *                          only when peer height is
                             *                          at/ahead of local
                             *                          (near-tip races defer to a
                             *                          direct BLOCK GET if none
                             *                          is already queued)
                             *   - known side-branch  → throttled fallback LIST until
                             *                          local best matches
                             * Chatty BESTCHAIN must not unthrottled-LIST or double-
                             * open TxResponseWindow the way the pre-#691 missing-tx
                             * path used to.  Behind peers cannot trigger unknown-
                             * tip fetch (historical height gate). */
                            if(hashBestChain != 0
                            && hashBestChain != TAO::Ledger::ChainState::hashBestChain.load())
                            {
                                vPendingBestChainRecovery.emplace_back(hashBestChain, nCurrentHeight);
                            }

                            break;
                        }


                        /* Standard type for na address. */
                        case TYPES::ADDRESS:
                        {
                            /* Check for subscription. */
                            if(!(nSubscriptions & SUBSCRIPTION::ADDRESS))
                                return debug::drop(NODE, "ADDRESS: unsolicited notification");

                            /* Get the base address. */
                            BaseAddress addr;
                            ssPacket >> addr;

                            /* We don't want to relay new addresses for client mode just yet. */
                            if(!config::fClient.load())
                            {
                                /* Add addresses to manager.. */
                                if(TRITIUM_SERVER->GetAddressManager() && addr.IsRoutable())
                                {
                                    /* Only output debug info if new address. Use the atomic Get()
                                     * overload so a concurrent removal/ban between a separate
                                     * Has()/Get() pair can't throw std::out_of_range. */
                                    LLP::TrustAddress addrInfo;
                                    if(TRITIUM_SERVER->GetAddressManager()->Get(addr, addrInfo))
                                    {
                                        /* Calculate how long it has been since last connection. */
                                        const uint64_t nTimeAway =
                                            (runtime::unifiedtimestamp() - addrInfo.nLastSeen);

                                        /* Special debug output for new address recurring time. */
                                        if(addrInfo.nLastSeen > runtime::unifiedtimestamp() || addrInfo.nLastSeen == 0)
                                            debug::log(0, NODE, "ACTION::NOTIFY: UPDATE ", addr.ToStringIP());
                                        else if(nTimeAway > 300) //only display if more than 5 minutes since last seen
                                        {
                                            /* Default time seen in minutes. */
                                            std::string strLastSeen =
                                                debug::safe_printstr((nTimeAway / 60), " MINUTES AGO");

                                            /* Handle if time seen is in hours. */
                                            if(nTimeAway > (60 * 60))
                                                strLastSeen = debug::safe_printstr((nTimeAway / (60 * 60)), " HOURS AGO");

                                            /* Handle if time seen is in days. */
                                            if(nTimeAway > (60 * 60 * 24))
                                                strLastSeen = debug::safe_printstr((nTimeAway / (60 * 60 * 24)), " DAYS AGO");

                                            debug::log(0, NODE, "ACTION::NOTIFY: ONLINE ", addr.ToStringIP(), " LAST SEEN ", strLastSeen);
                                        }
                                    }
                                    else
                                        debug::log(0, NODE, "ACTION::NOTIFY: NEW ", addr.ToStringIP());

                                    /* Add address to manager now. */
                                    TRITIUM_SERVER->GetAddressManager()->AddAddress(addr);
                                }
                            }

                            break;
                        }

                        /* Catch malformed notify binary streams. */
                        default:
                            return debug::drop(NODE, "ACTION::NOTIFY malformed binary stream");
                    }
                }

                /* WritePacket returns false if the send buffer is full, so a
                 * staged inventory GET must not be treated as queued. */
                if(ssResponse.size() != 0)
                    fInventoryGetQueued = WritePacket(NewMessage(ACTION::GET, ssResponse));

                if(fInventoryGetQueued)
                {
                    for(const auto& hash : setBlockInventoryGets)
                        blockInventoryRequests.Sent(hash, this);
                }
                else
                {
                    for(const auto& hash : setBlockInventoryGets)
                    {
                        blockInventoryRequests.Remove(hash, this, true);
                        if(!blockInventoryRequests.Defer(hash, this))
                            ++nInventoryOverflow;
                    }
                    setBlockInventoryGets.clear();
                }

                uint1024_t hashMiningTip;
                uint32_t nMiningTipHeight = 0;
                if(m_miningTipReports.Observe(fBestChainObserved, hashBestChain,
                    fBestHeightObserved, nCurrentHeight, hashMiningTip, nMiningTipHeight))
                    TAO::Ledger::ChainState::ObserveMiningPeer(
                        this, GetAddress().ToStringIP(), hashMiningTip, nMiningTipHeight);
                else if(fBestChainObserved || fBestHeightObserved)
                    TAO::Ledger::ChainState::InvalidatePartialMiningPeer(this,
                        fBestChainObserved, hashBestChain, fBestHeightObserved, nCurrentHeight);

                /* Run deferred BESTCHAIN recovery now that inventory GET
                 * queueing outcome is known. */
                for(const auto& pending : vPendingBestChainRecovery)
                {
                    if(DeferPeerBestRecoveryDuringSync())
                        break;

                    const bool fMatchingBlockGet = fInventoryGetQueued
                        && (setBlockInventoryGets.count(pending.first) != 0);
                    const bool fOutstandingBlockGet = fMatchingBlockGet
                        || blockInventoryRequests.Contains(pending.first, this);
                    TAO::Ledger::RequestBestChainBranchRecovery(
                        pending.first, pending.second, NODE.c_str(), this,
                        /*pfBranchSyncQueued=*/nullptr, fOutstandingBlockGet);
                }
                TryFinalizeSync();

                break;
            }


            /* Handle for ping command. */
            case ACTION::PING:
            {
                /* Get the nonce. */
                uint64_t nNonce = 0;
                ssPacket >> nNonce;

                /* Push the pong response. */
                PushMessage(ACTION::PONG, nNonce);

                /* Bump DDOS score. */
                if(fDDOS.load()) //a ping shouldn't be sent too much
                    DDOS->rSCORE += 10;

                break;
            }


            /* Handle a pong command. */
            case ACTION::PONG:
            {
                /* Get the nonce. */
                uint64_t nNonce = 0;
                ssPacket >> nNonce;

                /* If the nonce was not received or known from pong. */
                if(!mapLatencyTracker.count(nNonce))
                {
                    /* Bump DDOS score for spammed PONG messages. */
                    if(fDDOS.load())
                        DDOS->rSCORE += 10;

                    return true;
                }

                /* Calculate the Average Latency of the Connection. */
                nLatency = mapLatencyTracker[nNonce].ElapsedMilliseconds();
                mapLatencyTracker.erase(nNonce);

                /* Set the latency used for address manager within server */
                if(TRITIUM_SERVER->GetAddressManager())
                    TRITIUM_SERVER->GetAddressManager()->SetLatency(nLatency, GetAddress());

                /* Debug Level 3: output Node Latencies. */
                debug::log(3, NODE, "Latency (Nonce ", std::hex, nNonce, " - ", std::dec, nLatency, " ms)");

                break;
            }


            /* Standard type for a timeseed. */
            case TYPES::TIMESEED:
            {
                /* Check for subscription. */
                if(!(nSubscriptions & SUBSCRIPTION::TIMESEED))
                    return debug::drop(NODE, "TYPES::TIMESEED: unsolicited data");

                /* Check for authorized node. */
                if(!Authorized())
                    return debug::drop(NODE, "cannot send timeseed if not authorized");

                /* Check trust threshold. */
                if(nTrust < 60 * 60)
                    return debug::drop(NODE, "cannot send timeseed with no trust");

                /* Get the time seed from network. */
                int64_t nTimeSeed = 0;
                ssPacket >> nTimeSeed;

                /* Keep track of the time seeds if accepted. */
                debug::log(2, NODE, "timeseed ", nTimeSeed, " ACCEPTED");

                break;
            }


            /* Standard type for an address. */
            case TYPES::ADDRESS:
            {
                /* Check for subscription. */
                if(!(nSubscriptions & SUBSCRIPTION::ADDRESS))
                    return debug::drop(NODE, "TYPES::ADDRESS: unsolicited data");

                /* Get the base address. */
                BaseAddress addr;
                ssPacket >> addr;

                /* Add addresses to manager.. */
                if(!config::fClient.load() && TRITIUM_SERVER->GetAddressManager())
                    TRITIUM_SERVER->GetAddressManager()->AddAddress(addr);

                break;
            }


            /* Handle incoming block. */
            case TYPES::BLOCK:
            {
                /* Check for subscription. */
                //if(!(nSubscriptions & SUBSCRIPTION::BLOCK) && TAO::Ledger::nSyncSession.load() != nCurrentSession)
                //    return debug::drop(NODE, "TYPES::BLOCK: unsolicited data");

                /* Star the sync timer if this is the first sync block */
                if(!SYNCTIMER.Running())
                    SYNCTIMER.Start();

                /* Get the specifier. */
                uint8_t nSpecifier = 0;
                ssPacket >> nSpecifier;

                /* Switch based on specifier. */
                uint8_t nStatus = 0;
                switch(nSpecifier)
                {
                    /* Handle for a legacy transaction. */
                    case SPECIFIER::LEGACY:
                    {
                        /* Check for client mode since this method should never be called except by a client. */
                        if(config::fClient.load())
                            return debug::drop(NODE, "TYPES::BLOCK::LEGACY: disabled in -client mode");

                        /* Get the block from the stream. */
                        Legacy::LegacyBlock block;
                        ssPacket >> block;
                        blockInventoryRequests.Received(block.GetHash(), this);
                        CompleteBlockResponse(block.GetHash());

                        /* Process the block. */
                        TAO::Ledger::Process(block, nStatus, this);

                        break;
                    }

                    /* Handle for a tritium transaction. */
                    case SPECIFIER::TRITIUM:
                    {
                        /* Check for client mode since this method should never be called except by a client. */
                        if(config::fClient.load())
                            return debug::drop(NODE, "TYPES::BLOCK::TRITIUM: disabled in -client mode");

                        /* Get the block from the stream. */
                        TAO::Ledger::TritiumBlock block;
                        ssPacket >> block;
                        const auto hashBlock = block.GetHash();
                        blockInventoryRequests.Received(hashBlock, this);

                        /* [DoS prefilter] Reject oversized Prime vOffsets before
                         * they reach Check() / GetPrimeBits() and trigger expensive
                         * BIGNUM primality tests. This is an ingress-only policy (not
                         * a consensus rule) so it lives here rather than in Check(). */
                        if(block.GetChannel() == TAO::Ledger::CHANNEL::PRIME
                        && block.vOffsets.size() > LLP::FalconConstants::SUBMIT_BLOCK_PRIME_OFFSETS_MAX)
                        {
                            if(DDOS)
                                DDOS->rSCORE += 50;

                            return debug::drop(NODE, "TYPES::BLOCK::TRITIUM: prime vOffsets too long: ",
                                               block.vOffsets.size(), " (maximum ",
                                               LLP::FalconConstants::SUBMIT_BLOCK_PRIME_OFFSETS_MAX, ")");
                        }

                        /* Process the block. */
                        TAO::Ledger::Process(block, nStatus, this);
                        CompleteBlockResponse(hashBlock, &block.producer, nStatus);

                        /* Check for missing transactions. */
                        if(nStatus & TAO::Ledger::PROCESS::INCOMPLETE)
                        {
                            /* Log missing tx hashes for diagnostics. */
                            for(const auto& tx : block.vMissing)
                                debug::log(2, FUNCTION, "missing tx ", tx.second.SubString());

                            /* Re-request the block together with its missing transactions.
                             * If hashMissing is 0 the retry limit was reached; skip the
                             * normal per-tx re-request and escalate to full branch recovery. */
                            if(block.hashMissing != 0)
                            {
                                std::shared_ptr<TritiumNode> pnode = TRITIUM_SERVER->RandomConnection();
                                if(pnode != nullptr)
                                {
                                    try
                                    {
                                        pnode->RequestBlockWithTransactions(block.hashMissing);
                                    }
                                    catch(const std::exception& e)
                                    {
                                        debug::error(FUNCTION, e.what());
                                    }
                                }
                                else
                                    debug::notice(NODE, "could not find random connection for missing transactions");
                            }
                            else
                            {
                                const uint1024_t hashBlock = block.GetHash();
                                const uint32_t nEscalations =
                                    TAO::Ledger::MissingBranchRecoveryEscalations(hashBlock);

                                if(TAO::Ledger::IsMissingBranchRecoveryCapped(hashBlock))
                                {
                                    /* Throttle the "recovery cap exceeded" warning to at most
                                     * once per CAP_WARNING_THROTTLE_SECONDS per block hash.
                                     * Without throttling this warning fires once per arrival
                                     * per peer — potentially hundreds of times in a 2 ms
                                     * window during a multi-peer miss storm, worsening the
                                     * DataThread budget overruns it is meant to diagnose. */
                                    const uint64_t nNow = runtime::timestamp();
                                    bool fEmitWarning = false;
                                    {
                                        auto itW = mapCapWarningLastTime.find(hashBlock);
                                        if(itW == mapCapWarningLastTime.end()
                                        || nNow - itW->second >= CAP_WARNING_THROTTLE_SECONDS)
                                        {
                                            fEmitWarning = true;
                                            if(mapCapWarningLastTime.size() >= CAP_WARNING_THROTTLE_MAX_ENTRIES)
                                                mapCapWarningLastTime.clear();
                                            mapCapWarningLastTime[hashBlock] = nNow;
                                        }
                                    }

                                    if(fEmitWarning)
                                        debug::warning(NODE,
                                            "missing-tx branch recovery cap exceeded for block ",
                                            hashBlock.SubString(),
                                            " height=", block.nHeight,
                                            " escalations=", nEscalations,
                                            " cap=", TAO::Ledger::MAX_BRANCH_RECOVERY_ESCALATIONS,
                                            "; suppressing further branch re-request traffic for this block. ",
                                            "Manual operator intervention may be required (e.g. peer refresh or resync).");

                                    /* Even when capped, send one throttled ancestor-
                                     * anchored branch sync so the orphan pool can
                                     * drain if the correct chain becomes available.
                                     * The blacklist in Process() prevents per-block
                                     * work; this LIST is the only outgoing traffic
                                     * that still makes sense at this stage.
                                     *
                                     * Key: throttle by block.hashPrevBlock (the missing
                                     * ancestor) — the same key used by the orphan-insert
                                     * path in Process() — so the drain-loop erase(
                                     * hashParent) cleanup is always effective. */
                                    if(TAO::Ledger::ShouldSendBranchSyncRequest(block.hashPrevBlock))
                                    {
                                        /* Use SPECIFIER::TRANSACTIONS (not SYNC): post-sync
                                         * recovery must deliver inline transactions via the
                                         * TRITIUM-tagged path; SYNC blocks are rejected as
                                         * "unsolicited" once fSynchronized == true. */
                                        const uint1024_t hashTarget =
                                            TAO::Ledger::ChainState::hashBestChain.load();
                                        const uint1024_t hashStop =
                                            hashBestChain != 0 ? hashBestChain : hashBlock;
                                        RequestBlockBranch(hashTarget, hashStop);
                                    }

                                    break;
                                }

                                /* The per-tx re-request path was exhausted by Process().
                                 * The retry counter has been reset so future arrivals of
                                 * this block get fresh retries, but we also need a
                                 * different recovery path:
                                 *
                                 *  1. Attempt peer-best-chain recovery (no-op if the
                                 *     peer's block isn't on disk yet, but free to try).
                                 *  2. Re-request the full branch from this peer via
                                 *     locator so all blocks arrive with their transactions
                                 *     in a consistent sequence, bypassing the local
                                 *     mempool state that may be tied to a stale fork.
                                 *  3. Also request the full block+txs from a random peer
                                 *     whose mempool/disk state may differ.
                                 */
                                debug::warning(NODE,
                                    "missing-tx retry limit reached for block ",
                                    hashBlock.SubString(),
                                    " height=", block.nHeight,
                                    " escalation=", nEscalations,
                                    "/", TAO::Ledger::MAX_BRANCH_RECOVERY_ESCALATIONS,
                                    "; escalating to branch recovery");

                                /* 1-2. Coordinated branch recovery + fallback LIST.  AttemptPeerBestChainRecovery
                                 *    may already queue a locator LIST (orphan walk / far tip).  The helper
                                 *    skips the identical fallback LIST in that case so we do not double-
                                 *    request the branch or replace the first TxResponseWindow on this peer.
                                 *    SPECIFIER::TRANSACTIONS (not SYNC): SYNC blocks are rejected as
                                 *    "unsolicited" after initial sync completes (fSynchronized == true). */
                                TAO::Ledger::RequestMissingTxBranchRecovery(
                                    hashBestChain, hashBlock, nCurrentHeight, NODE.c_str(), this);

                                /* 3. Request the full block + inline transactions from
                                 *    a different random peer whose disk/mempool state
                                 *    may not be affected by the local fork. */
                                {
                                    std::shared_ptr<TritiumNode> pRandomNode =
                                        TRITIUM_SERVER->RandomConnection();
                                    if(pRandomNode != nullptr)
                                    {
                                        try
                                        {
                                            pRandomNode->RequestBlockWithTransactions(hashBlock);
                                        }
                                        catch(const std::exception& e)
                                        {
                                            debug::error(FUNCTION, e.what());
                                        }
                                    }
                                    else
                                        debug::notice(NODE,
                                            "could not find random connection for block recovery re-fetch");
                                }

                                /* 4. Distribute missing transaction hash requests across
                                 *    a small set of distinct peers (round-robin) so
                                 *    recovery does not rely on one node's mempool. */
                                {
                                    if(block.vMissing.empty())
                                    {
                                        debug::notice(NODE,
                                            "branch recovery escalated with no missing tx hashes available for per-tx fanout");
                                        break;
                                    }

                                    const auto vPeers = TRITIUM_SERVER->GetConnections();
                                    std::set<uint64_t> setSessions;
                                    std::vector<std::shared_ptr<TritiumNode>> vFanoutPeers;

                                    for(const auto& pPeer : vPeers)
                                    {
                                        if(!pPeer || !pPeer->Connected()
                                        || pPeer->nCurrentSession == 0
                                        || pPeer->nCurrentSession == nCurrentSession)
                                            continue;

                                        /* Connection vectors can briefly contain entries for
                                         * multiple data-lane objects that map to the same
                                         * session during handoff/reconnect windows, so dedupe
                                         * by session before fanout selection. */
                                        if(!setSessions.insert(pPeer->nCurrentSession).second)
                                            continue;

                                        vFanoutPeers.push_back(pPeer);
                                        if(vFanoutPeers.size() >= ACTION::MISSING_TX_RECOVERY_PEER_FANOUT)
                                            break;
                                    }

                                    if(vFanoutPeers.empty())
                                    {
                                        debug::notice(NODE,
                                            "could not find distinct peers for per-tx missing recovery fanout");
                                    }
                                    else
                                    {
                                        uint32_t nPeerIndex = 0;
                                        for(const auto& missing : block.vMissing)
                                        {
                                            const auto& pPeer =
                                                vFanoutPeers[nPeerIndex % vFanoutPeers.size()];
                                            ++nPeerIndex;

                                            try
                                            {
                                                if(missing.first == TAO::Ledger::TRANSACTION::LEGACY)
                                                {
                                                    pPeer->PushMessage(ACTION::GET,
                                                        uint8_t(SPECIFIER::LEGACY),
                                                        uint8_t(TYPES::TRANSACTION),
                                                        missing.second);
                                                }
                                                else
                                                {
                                                    pPeer->PushMessage(ACTION::GET,
                                                        uint8_t(TYPES::TRANSACTION),
                                                        missing.second);
                                                }
                                            }
                                            catch(const std::exception& e)
                                            {
                                                debug::error(FUNCTION, e.what());
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        break;
                    }

                    /* Handle for a sync block. */
                    case SPECIFIER::SYNC:
                    {
                        /* Check for client mode since this method should never be called except by a client. */
                        if(config::fClient.load())
                            return debug::drop(NODE, "TYPES::BLOCK::SYNC: disabled in -client mode");

                        /* Check if this is an unsolicited sync block. */
                        /* Capture a diagnostic snapshot once so the rejection
                         * decision and any emitted warning describe the same
                         * observed state, even if those atomics move again
                         * before the warning is formatted. Relaxed loads are
                         * intentional here: the stale-SYNC guard only needs
                         * the currently observed values for this packet, so
                         * correctness does not depend on synchronizing another
                         * thread's updates into a single cross-atomic view.
                         * The warning is diagnostic rather than a consistency
                         * guarantee across multiple atomics. */
                        const uint64_t nSyncSession =
                            TAO::Ledger::nSyncSession.load(std::memory_order_relaxed);
                        const bool fAlreadySynchronized =
                            fSynchronized.load(std::memory_order_relaxed);
                        if(nCurrentSession != nSyncSession || fAlreadySynchronized)
                        {
                            const uint64_t nNow = runtime::timestamp();
                            StaleSyncWarningDecision decision;
                            {
                                std::lock_guard<std::mutex> lock(STALE_SYNC_WARNING_MUTEX);
                                decision = RecordStaleSyncWarningEvent(
                                    mapStaleSyncWarningStates, nCurrentSession, nNow);
                            }

                            if(decision.fEmitWarning)
                            {
                                debug::warning(FUNCTION,
                                    "ignoring unsolicited sync block from session ", std::hex,
                                    nCurrentSession, " sync_session=", nSyncSession,
                                    std::dec, " synchronized=", fAlreadySynchronized,
                                    " suppressed=", decision.nSuppressedBlocks);
                            }

                            break;
                        }

                        /* Get the block from the stream. */
                        TAO::Ledger::SyncBlock block;
                        ssPacket >> block;
                        blockInventoryRequests.Received(block.GetHash(), this);

                        /* Check version switch. */
                        if(block.nVersion >= 7)
                        {
                            /* Build a tritium block from sync block. */
                            TAO::Ledger::TritiumBlock tritium(block);

                            /* Verbose debug output. */
                            if(config::nVerbose >= 3)
                                debug::log(3, FUNCTION, "received sync block ", tritium.GetHash().SubString(), " height = ", block.nHeight);

                            /* Process the block. */
                            TAO::Ledger::Process(tritium, nStatus);
                        }
                        else
                        {
                            /* Build a tritium block from sync block. */
                            Legacy::LegacyBlock legacy(block);

                            /* Verbose debug output. */
                            if(config::nVerbose >= 3)
                                debug::log(3, FUNCTION, "received sync block ", legacy.GetHash().SubString(), " height = ", block.nHeight);

                            /* Process the block. */
                            TAO::Ledger::Process(legacy, nStatus);
                        }

                        break;
                    }


                    /* Handle for a tritium transaction. */
                    case SPECIFIER::CLIENT:
                    {
                        /* Get the block from the stream. */
                        TAO::Ledger::ClientBlock block;
                        ssPacket >> block;
                        blockInventoryRequests.Received(block.GetHash(), this);

                        /* [DoS prefilter] Reject oversized Prime vOffsets before
                         * they reach Check() / GetPrimeBits() and trigger expensive
                         * BIGNUM primality tests. Ingress-only policy, not a consensus rule. */
                        if(block.GetChannel() == TAO::Ledger::CHANNEL::PRIME
                        && block.vOffsets.size() > LLP::FalconConstants::SUBMIT_BLOCK_PRIME_OFFSETS_MAX)
                        {
                            if(DDOS)
                                DDOS->rSCORE += 50;

                            return debug::drop(NODE, "TYPES::BLOCK::CLIENT: prime vOffsets too long: ",
                                               block.vOffsets.size(), " (maximum ",
                                               LLP::FalconConstants::SUBMIT_BLOCK_PRIME_OFFSETS_MAX, ")");
                        }

                        /* Process the block. */
                        TAO::Ledger::Process(block, nStatus);

                        /* Check for duplicate and ask for previous block. */
                        if(!(nStatus & TAO::Ledger::PROCESS::DUPLICATE)
                        && !(nStatus & TAO::Ledger::PROCESS::IGNORED)
                        &&  (nStatus & TAO::Ledger::PROCESS::ORPHAN))
                        {
                            /* Ask for list of blocks. */
                            PushMessage(ACTION::LIST,
                                uint8_t(SPECIFIER::CLIENT),
                                uint8_t(TYPES::BLOCK),
                                uint8_t(TYPES::LOCATOR),
                                TAO::Ledger::Locator(TAO::Ledger::ChainState::hashBestChain.load()),
                                uint1024_t(block.hashPrevBlock)
                            );
                        }

                        /* Log received. */
                        debug::log(3, FUNCTION, "received client block ", block.GetHash().SubString(), " height = ", block.nHeight);

                        break;
                    }

                    /* Default catch all. */
                    default:
                        return debug::drop(NODE, "invalid type specifier for block");
                }

                /* Check for specific status messages. */
                if(nStatus & TAO::Ledger::PROCESS::ACCEPTED)
                {
                    /* Reset the fails and orphans. */
                    nConsecutiveOrphans = 0;
                    nConsecutiveFails   = 0;

                    /* Reset last time received. */
                    if(nCurrentSession == TAO::Ledger::nSyncSession.load())
                        nLastTimeReceived.store(runtime::timestamp());
                }

                /* Check for failure status messages. */
                if(nStatus & TAO::Ledger::PROCESS::REJECTED)
                    ++nConsecutiveFails;

                /* Check for orphan status messages. */
                if(nStatus & TAO::Ledger::PROCESS::ORPHAN)
                    ++nConsecutiveOrphans;

                /* Detect large orphan chains and ask for new blocks from origin again. */
                if(nConsecutiveOrphans >= 10000)
                {
                    /* Purge the orphan pool AND all correlated recovery state so
                     * that blacklist / escalation entries computed against the now-
                     * discarded orphan graph don't persist as stale data and cause
                     * legitimate future blocks to be silently IGNORED. */
                    TAO::Ledger::PurgeOrphanRecoveryState("nConsecutiveOrphans>=10000");

                    /* Switch to another available node. */
                    if(TAO::Ledger::ChainState::Synchronizing() && TAO::Ledger::nSyncSession.load() == nCurrentSession)
                        SwitchNode();

                    /* Disconnect from a node with large orphan chain. */
                    return debug::drop(NODE, "node reached orphan limit");
                }

                /* Check for failure limit on node. */
                if(nConsecutiveFails >= 10000)
                {
                    /* Switch to another available node. */
                    if(TAO::Ledger::ChainState::Synchronizing())
                    {
                        /* If this is our sync session, switch nodes and restart syncing. */
                        if(TAO::Ledger::nSyncSession.load() == nCurrentSession)
                        {
                            SwitchNode();
                            return true;
                        }

                        return debug::drop(NODE, "has sent ", nConsecutiveFails, " invalid consecutive blocks");
                    }

                    /* Drop pesky nodes. */
                    return debug::ban(this, NODE, "has sent ", nConsecutiveFails, " invalid consecutive objects");
                }

                break;
            }


            /* Handle incoming transaction. */
            case TYPES::TRANSACTION:
            {
                const bool fSubscribed = (nSubscriptions & SUBSCRIPTION::TRANSACTION) != 0;
                const auto useBlockWindow = [](TxResponseWindow* window)
                {
                    /* Keep an exhausted window in order until its completion arrives. */
                    if(!window || window->IsBudgetExhausted())
                        return false;
                    ++window->nTxCount;
                    return true;
                };

                uint8_t nSpecifier = 0;
                ssPacket >> nSpecifier;

                if(!fSubscribed)
                {
                    LOCK(m_txRespWindowMutex);
                    auto* window = OldestBlockResponse(runtime::timestamp());
                    if(nSpecifier != SPECIFIER::TRITIUM)
                    {
                        if(!useBlockWindow(window))
                            return debug::drop(NODE, "TYPES::TRANSACTION: unsolicited data");
                    }
                    else if(!window || window->IsBudgetExhausted())
                    {
                        const auto now = std::chrono::steady_clock::now();
                        if(std::none_of(m_pendingTxRequests.begin(), m_pendingTxRequests.end(),
                            [now](const auto& request) { return request.second.deadline > now; }))
                            return debug::drop(NODE, "TYPES::TRANSACTION: unsolicited data");
                    }
                }

                /* Switch based on type. */
                switch(nSpecifier)
                {
                    /* Handle for a legacy transaction. */
                    case SPECIFIER::LEGACY:
                    {
                        /* Get the transction from the stream. */
                        Legacy::Transaction tx;
                        ssPacket >> tx;

                        /* Cache our txid. */
                        const uint512_t hashTx = tx.GetHash();

                        /* Only process if transaction is not on disk. */
                        if(!LLD::Legacy->HasTx(hashTx, TAO::Ledger::FLAGS::MEMPOOL))
                        {
                            /* Accept into memory pool. */
                            if(TAO::Ledger::mempool.Accept(tx, this))
                            {
                                /* Relay the transaction notification. */
                                TRITIUM_SERVER->Relay
                                (
                                    ACTION::NOTIFY,
                                    uint8_t(SPECIFIER::LEGACY),
                                    uint8_t(TYPES::TRANSACTION),
                                    hashTx
                                );

                                /* Reset consecutive failures. */
                                nConsecutiveFails   = 0;
                                nConsecutiveOrphans = 0;
                            }
                            else
                            {
                                /* Check for obsolete transaction version and ban accordingly. */
                                if(tx.nVersion != Legacy::TRANSACTION_CURRENT_VERSION)
                                    return debug::drop(NODE, "invalid transaction version ", tx.nVersion, ", dropping node");

                                /* Only ban-score hard rejects. Soft mempool
                                 * failures (orphan / conflict / deferred) are
                                 * local-state results, not peer faults. */
                                if(TAO::Ledger::mempool.Rejected(hashTx))
                                    ++nConsecutiveFails;
                            }
                        }

                        break;
                    }

                    /* Handle for a tritium transaction. */
                    case SPECIFIER::TRITIUM:
                    {
                        /* Get the transction from the stream. */
                        TAO::Ledger::Transaction tx;
                        ssPacket >> tx;

                        /* Cache our txid. */
                        const uint512_t hashTx = tx.GetHash();

                        {
                            LOCK(m_txRespWindowMutex);
                            const auto request = m_pendingTxRequests.find(hashTx);
                            const bool fPending = request != m_pendingTxRequests.end()
                                && request->second.deadline > std::chrono::steady_clock::now();

                            auto* window = OldestBlockResponse(runtime::timestamp());
                            if(fPending)
                            {
                                /* A matching body still needs a valid signature during sync. */
                                if(!tx.VerifySignature())
                                    return debug::drop(NODE, "TYPES::TRANSACTION: invalid requested transaction signature");

                                if(window && window->nRequestId <= request->second.nBlockRequestId)
                                {
                                    if(!fSubscribed && !useBlockWindow(window))
                                        return debug::drop(NODE, "TYPES::TRANSACTION: block response budget exhausted");
                                }
                                else
                                    m_pendingTxRequests.erase(request);
                            }
                            else if(!fSubscribed && !useBlockWindow(window))
                                return debug::drop(NODE, "TYPES::TRANSACTION: unsolicited data");
                        }

                        /* Only process if transaction is not on disk. */
                        if(!LLD::Ledger->HasTx(hashTx, TAO::Ledger::FLAGS::MEMPOOL))
                        {
                            /* Accept into memory pool. */
                            if(TAO::Ledger::mempool.Accept(tx, this))
                            {
                                /* Relay the transaction notification. */
                                TRITIUM_SERVER->Relay
                                (
                                    /* Standard transaction relay. */
                                    ACTION::NOTIFY,
                                    uint8_t(TYPES::TRANSACTION),
                                    hashTx,

                                    /* Handle sigchain related notifications. */
                                    uint8_t(TYPES::SIGCHAIN),
                                    tx.hashGenesis,
                                    hashTx
                                );

                                /* Reset consecutive failures. */
                                nConsecutiveFails   = 0;
                                nConsecutiveOrphans = 0;
                            }
                            else
                            {
                                /* Check for obsolete transaction version and ban accordingly. */
                                if(!TAO::Ledger::TransactionVersionActive(tx.nTimestamp, tx.nVersion))
                                    return debug::drop(NODE, "invalid transaction version ", tx.nVersion, ", dropping node");

                                /* Only ban-score hard rejects. Soft mempool
                                 * failures (orphan / conflict / deferred) are
                                 * local-state results, not peer faults — a
                                 * CONFLICTED-prev cascade must not drive the
                                 * 10000-fail ban path while BESTCHAIN continues. */
                                if(TAO::Ledger::mempool.Rejected(hashTx))
                                    ++nConsecutiveFails;
                            }
                        }

                        break;
                    }

                    /* Default catch all. */
                    default:
                        return debug::drop(NODE, "invalid type specifier for transaction");
                }

                /* Check for failure limit on node. */
                if(nConsecutiveFails >= 10000)
                {
                    /* Only drop the node when syncronizing the chain. */
                    if(TAO::Ledger::ChainState::Synchronizing())
                        return debug::drop(NODE, "has sent ", nConsecutiveFails, " invalid consecutive transactions");

                    /* Otherwise ban this node for consecutive failures. */
                    return debug::ban(this, NODE, "has sent ", nConsecutiveFails, " invalid consecutive transactions");
                }


                /* Check for orphan limit on node. */
                if(nConsecutiveOrphans >= 10000)
                {
                    /* [C3] Mirror the BLOCK-type orphan-limit handling above:
                     * a transaction-orphan storm (e.g. out-of-sequence sigchain
                     * transactions during a fork/reorg) hits this same limit, but
                     * previously only the BLOCK path would hand synchronization
                     * off to another node. Without this, a node stuck syncing
                     * against a peer that is itself behind on a losing fork could
                     * sit on the tx-orphan limit without ever being told to try a
                     * different sync source. */
                    if(TAO::Ledger::ChainState::Synchronizing() && TAO::Ledger::nSyncSession.load() == nCurrentSession)
                        SwitchNode();

                    return debug::drop(NODE, "TX::node reached ORPHAN limit");
                }

                break;
            }


            /* Handle incoming merkle transaction. */
            case TYPES::MERKLE:
            {
                /* Check for subscription. */
                if(!config::fClient.load())
                    return debug::drop(NODE, "TYPES::MERKLE: unavailable when not in -client mode");

                //if(!(nSubscriptions & SUBSCRIPTION::SIGCHAIN))
                //    return debug::drop(NODE, "TYPES::MERKLE: unsolicited data");

                /* Get the specifier. */
                uint8_t nSpecifier = 0;
                ssPacket >> nSpecifier;

                /* Switch based on type. */
                switch(nSpecifier)
                {
                    /* Handle for a legacy transaction. */
                    case SPECIFIER::LEGACY:
                    {
                        /* Get the transction from the stream. */
                        Legacy::MerkleTx tx;
                        ssPacket >> tx;

                        /* Cache the txid. */
                        const uint512_t hashTx = tx.GetHash();

                        /* Run basic merkle tx checks */
                        if(!tx.Verify())
                            return debug::drop(NODE, "FLAGS::LOOKUP: ", hashTx.SubString(), " REJECTED: ", debug::GetLastError());

                        /* Start our ACID transaction in case we have any failures here. */
                        { LOCK(CLIENT_MUTEX);

                            /* Abort this MERKLE journal if indexing throws on this network thread. */
                            LLD::TransactionGuard txn(TAO::Ledger::FLAGS::BLOCK, LLD::INSTANCES::MERKLE);
                            if(!txn)
                                return debug::drop(NODE, "FLAGS::LOOKUP: ", hashTx.SubString(), " REJECTED: ", debug::GetLastError());

                            /* Build indexes if we don't have them. */
                            if(!LLD::Client->HasIndex(hashTx))
                            {
                                /* Commit transaction to disk. */
                                if(!LLD::Client->WriteTx(hashTx, tx))
                                    return debug::abort(TAO::Ledger::FLAGS::BLOCK, LLD::INSTANCES::MERKLE, FUNCTION, "failed to write transaction");

                                /* Index the transaction to it's block. */
                                if(!LLD::Client->IndexBlock(hashTx, tx.hashBlock))
                                    return debug::abort(TAO::Ledger::FLAGS::BLOCK, LLD::INSTANCES::MERKLE, FUNCTION, "failed to write block indexing entry");
                            }

                            /* Add an indexing event. */
                            TAO::API::Indexing::IndexDependant(hashTx, tx);

                            /* Commit our ACID transaction across LLD instances. */
                            if(!LLD::TxnCommit(TAO::Ledger::FLAGS::BLOCK, LLD::INSTANCES::MERKLE))
                                return debug::error(FUNCTION, hashTx.SubString(), " REJECTED: failed to commit merkle transaction");
                            txn.Release();
                        }

                        /* Verbose=3 dumps transaction data. */
                        if(config::nVerbose >= 3)
                            tx.print();

                        /* Write Success to log. */
                        debug::log(3, "MERKLE::LEGACY: ", hashTx.SubString(), " ACCEPTED");

                        break;
                    }

                    /* Handle for a tritium transaction. */
                    case SPECIFIER::TRITIUM:
                    case SPECIFIER::DEPENDANT:
                    {
                        /* Get the transction from the stream. */
                        TAO::Ledger::MerkleTx tx;
                        ssPacket >> tx;

                        /* Cache the txid. */
                        const uint512_t hashTx = tx.GetHash();

                        /* Check for empty merkle tx. */
                        if(tx.hashBlock != 0)
                        {
                            /* Verbose=3 dumps transaction data. */
                            if(config::nVerbose >= 3)
                                tx.print();

                            /* Run basic merkle tx checks */
                            if(!tx.Verify())
                                return debug::error(FUNCTION, hashTx.SubString(), " REJECTED: ", debug::GetLastError());

                            /* Start our ACID transaction in case we have any failures here. */
                            { LOCK(CLIENT_MUTEX);

                                /* Abort this MERKLE journal if connect or indexing throws after begin. */
                                LLD::TransactionGuard txn(TAO::Ledger::FLAGS::BLOCK, LLD::INSTANCES::MERKLE);
                                if(!txn)
                                    return debug::error(FUNCTION, hashTx.SubString(), " REJECTED: ", debug::GetLastError());

                                /* Only write to disk and index if not completed already. */
                                if(!LLD::Client->HasIndex(hashTx))
                                {
                                    /* Commit transaction to disk. */
                                    if(!LLD::Client->WriteTx(hashTx, tx))
                                        return debug::abort(TAO::Ledger::FLAGS::BLOCK, LLD::INSTANCES::MERKLE, FUNCTION, "failed to write transaction");

                                    /* Index the transaction to it's block. */
                                    if(!LLD::Client->IndexBlock(hashTx, tx.hashBlock))
                                        return debug::abort(TAO::Ledger::FLAGS::BLOCK, LLD::INSTANCES::MERKLE, FUNCTION, "failed to write block indexing entry");
                                }

                                /* Dependant specifier only needs to index dependant. */
                                if(nSpecifier == SPECIFIER::DEPENDANT)
                                    TAO::API::Indexing::IndexDependant(hashTx, tx);
                                else
                                {
                                    /* Connect transaction in memory. */
                                    if(!tx.Connect(TAO::Ledger::FLAGS::BLOCK))
                                        return debug::abort(TAO::Ledger::FLAGS::BLOCK, LLD::INSTANCES::MERKLE, FUNCTION, hashTx.SubString(), " REJECTED: ", debug::GetLastError());

                                    /* Add an indexing event. */
                                    TAO::API::Indexing::IndexSigchain(hashTx);
                                }

                                /* Commit our ACID transaction across LLD instances. */
                                if(!LLD::TxnCommit(TAO::Ledger::FLAGS::BLOCK, LLD::INSTANCES::MERKLE))
                                    return debug::error(FUNCTION, hashTx.SubString(), " REJECTED: failed to commit merkle transaction");
                                txn.Release();
                            }

                            /* Write Success to log. */
                            debug::log(3, "MERKLE::TRITIUM: ", hashTx.SubString(), " ACCEPTED");
                        }
                        else
                        {
                            debug::log(0, "No merkle branch for tx ", hashTx.SubString());
                            TAO::Ledger::mempool.Accept(tx, this);
                        }

                        break;
                    }

                    /* Default catch all. */
                    default:
                        return debug::drop(NODE, "TYPES::MERKLE: invalid type specifier for TYPES::MERKLE");
                }

                break;
            }


            /* Handle an event trigger. */
            case TYPES::TRIGGER:
            {
                /* De-serialize the trigger nonce. */
                ssPacket >> nTriggerNonce;

                break;
            }


            /* Handle an event trigger. */
            case RESPONSE::COMPLETED:
            {
                /* De-serialize the trigger nonce. */
                uint64_t nNonce = 0;
                ssPacket >> nNonce;

                CompleteBlockResponseWindow(nNonce);
                TriggerEvent(INCOMING.MESSAGE, nNonce);

                break;
            }

            default:
                return debug::drop(NODE, "invalid protocol message ", INCOMING.MESSAGE);
        }

        /* Check for authorization. */
        if(fDDOS.load() && !Authorized())
            DDOS->rSCORE += 5; //untrusted nodes get less requests

        /* Check for a version message. */
        if(nProtocolVersion == 0 || nCurrentSession == 0)
            return debug::drop(NODE, "first message wasn't a version message");

        return true;
    }


    /*  Non-Blocking Packet reader to build a packet from TCP Connection.
     *  This keeps thread from spending too much time for each Connection. */
    void TritiumNode::ReadPacket()
    {
        if(!INCOMING.Complete())
        {
            /** Handle Reading Packet Length Header. **/
            if(!INCOMING.Header())
            {
                const int32_t nAvailable = Available();
                if(nAvailable > 0)
                {
                    std::vector<uint8_t> bytes(std::min<size_t>(nAvailable, 8 - vIncomingHeader.size()));
                    const int32_t nRead = Read(bytes, bytes.size());
                    if(nRead > 0)
                        vIncomingHeader.insert(vIncomingHeader.end(), bytes.begin(), bytes.begin() + nRead);
                }

                if(vIncomingHeader.size() == 8)
                {
                    DataStream ssHeader(vIncomingHeader, SER_NETWORK, MIN_PROTO_VERSION);
                    ssHeader >> INCOMING;
                    vIncomingHeader.clear();
                    Event(EVENTS::HEADER);
                }
            }

            /** Handle Reading Packet Data. **/
            uint32_t nAvailable = Available();
            if(INCOMING.Header() && nAvailable > 0 && !INCOMING.IsNull() && INCOMING.DATA.size() < INCOMING.LENGTH)
            {
                /* The maximum number of bytes to read is th number of bytes specified in the message length,
                   minus any already read on previous reads*/
                uint32_t nMaxRead = (uint32_t)(INCOMING.LENGTH - INCOMING.DATA.size());

                /* Vector to receve the read bytes. This should be the smaller of the number of bytes currently available or the
                   maximum amount to read */
                std::vector<uint8_t> DATA(std::min(nAvailable, nMaxRead), 0);

                /* Read up to the buffer size. */
                int32_t nRead = Read(DATA, DATA.size());

                /* If something was read, insert it into the packet data.  NOTE: that due to SSL packet framing we could end up
                   reading less bytes than appear available.  Therefore we only copy the number of bytes actually read */
                if(nRead > 0)
                    INCOMING.DATA.insert(INCOMING.DATA.end(), DATA.begin(), DATA.begin() + nRead);

                /* If the packet is now considered complete, fire the packet complete event */
                if(INCOMING.Complete())
                    Event(EVENTS::PACKET, static_cast<uint32_t>(DATA.size()));
            }
        }
    }


    /* Determine if a node is authorized and therfore trusted. */
    bool TritiumNode::Authorized() const
    {
        return hashGenesis != 0 && fAuthorized;
    }


    /* Unsubscribe from another node for notifications. */
    void TritiumNode::Unsubscribe(const uint16_t nFlags)
    {
        /* Set the timestamp that we unsubscribed at. */
        nUnsubscribed = runtime::timestamp();

        /* Unsubscribe over the network. */
        Subscribe(nFlags, false);
    }


    /* Subscribe to another node for notifications. */
    void TritiumNode::Subscribe(const uint16_t nFlags, bool fSubscribe)
    {
        /* Build subscription message. */
        DataStream ssMessage(SER_NETWORK, MIN_PROTO_VERSION);

        /* Check for block. */
        if(nFlags & SUBSCRIPTION::BLOCK)
        {
            /* Build the message. */
            ssMessage << uint8_t(TYPES::BLOCK);

            /* Check for subscription. */
            if(fSubscribe)
            {
                /* Set the flag. */
                nSubscriptions |=  SUBSCRIPTION::BLOCK;

                /* Debug output. */
                debug::log(3, NODE, "SUBSCRIBING TO BLOCK ", std::bitset<16>(nSubscriptions));
            }
            else
            {
                /* Debug output. */
                debug::log(3, NODE, "UNSUBSCRIBING FROM BLOCK ", std::bitset<16>(nSubscriptions));
            }
        }

        /* Check for transaction. */
        if(nFlags & SUBSCRIPTION::TRANSACTION)
        {
            /* Build the message. */
            ssMessage << uint8_t(TYPES::TRANSACTION);

            /* Check for subscription. */
            if(fSubscribe)
            {
                /* Set the flag. */
                nSubscriptions |=  SUBSCRIPTION::TRANSACTION;

                /* Debug output. */
                debug::log(3, NODE, "SUBSCRIBING TO TRANSACTION ", std::bitset<16>(nSubscriptions));
            }
            else
            {
                /* Debug output. */
                debug::log(3, NODE, "UNSUBSCRIBING FROM TRANSACTION ", std::bitset<16>(nSubscriptions));
            }
        }

        /* Check for time seed. */
        if(nFlags & SUBSCRIPTION::TIMESEED)
        {
            /* Build the message. */
            ssMessage << uint8_t(TYPES::TIMESEED);

            /* Check for subscription. */
            if(fSubscribe)
            {
                /* Set the flag. */
                nSubscriptions |=  SUBSCRIPTION::TIMESEED;

                /* Debug output. */
                debug::log(3, NODE, "SUBSCRIBING TO TIMESEED ", std::bitset<16>(nSubscriptions));
            }
            else
            {
                /* Debug output. */
                debug::log(3, NODE, "UNSUBSCRIBING FROM TIMESEED ", std::bitset<16>(nSubscriptions));
            }
        }

        /* Check for height. */
        if(nFlags & SUBSCRIPTION::BESTHEIGHT)
        {
            /* Build the message. */
            ssMessage << uint8_t(TYPES::BESTHEIGHT);

            /* Check for subscription. */
            if(fSubscribe)
            {
                /* Set the flag. */
                nSubscriptions |=  SUBSCRIPTION::BESTHEIGHT;

                /* Debug output. */
                debug::log(3, NODE, "SUBSCRIBING TO BESTHEIGHT ", std::bitset<16>(nSubscriptions));
            }
            else
            {
                /* Debug output. */
                debug::log(3, NODE, "UNSUBSCRIBING FROM BESTHEIGHT ", std::bitset<16>(nSubscriptions));
            }
        }

        /* Check for checkpoint. */
        if(nFlags & SUBSCRIPTION::CHECKPOINT)
        {
            /* Build the message. */
            ssMessage << uint8_t(TYPES::CHECKPOINT);

            /* Check for subscription. */
            if(fSubscribe)
            {
                /* Set the flag. */
                nSubscriptions |=  SUBSCRIPTION::CHECKPOINT;

                /* Debug output. */
                debug::log(3, NODE, "SUBSCRIBING TO CHECKPOINT ", std::bitset<16>(nSubscriptions));
            }
            else
            {
                /* Debug output. */
                debug::log(3, NODE, "UNSUBSCRIBING FROM CHECKPOINT ", std::bitset<16>(nSubscriptions));
            }
        }

        /* Check for address. */
        if(nFlags & SUBSCRIPTION::ADDRESS)
        {
            /* Build the message. */
            ssMessage << uint8_t(TYPES::ADDRESS);

            /* Check for subscription. */
            if(fSubscribe)
            {
                /* Set the flag. */
                nSubscriptions |=  SUBSCRIPTION::ADDRESS;

                /* Debug output. */
                debug::log(3, NODE, "SUBSCRIBING TO ADDRESS ", std::bitset<16>(nSubscriptions));
            }
            else
            {
                /* Debug output. */
                debug::log(3, NODE, "UNSUBSCRIBING FROM ADDRESS ", std::bitset<16>(nSubscriptions));
            }
        }

        /* Check for last. */
        if(nFlags & SUBSCRIPTION::LASTINDEX)
        {
            /* Build the message. */
            ssMessage << uint8_t(TYPES::LASTINDEX);

            /* Check for subscription. */
            if(fSubscribe)
            {
                /* Set the flag. */
                nSubscriptions |=  SUBSCRIPTION::LASTINDEX;

                /* Debug output. */
                debug::log(3, NODE, "SUBSCRIBING TO LASTINDEX ", std::bitset<16>(nSubscriptions));
            }
            else
            {
                /* Debug output. */
                debug::log(3, NODE, "UNSUBSCRIBING FROM LASTINDEX ", std::bitset<16>(nSubscriptions));
            }
        }

        /* Check for last. */
        if(nFlags & SUBSCRIPTION::BESTCHAIN)
        {
            /* Build the message. */
            ssMessage << uint8_t(TYPES::BESTCHAIN);

            /* Check for subscription. */
            if(fSubscribe)
            {
                /* Set the flag. */
                nSubscriptions |=  SUBSCRIPTION::BESTCHAIN;

                /* Debug output. */
                debug::log(3, NODE, "SUBSCRIBING TO BESTCHAIN ", std::bitset<16>(nSubscriptions));
            }
            else
            {
                /* Debug output. */
                debug::log(3, NODE, "UNSUBSCRIBING FROM BESTCHAIN ", std::bitset<16>(nSubscriptions));
            }
        }


        /* Check for sigchain. */
        if(nFlags & SUBSCRIPTION::SIGCHAIN)
        {
            /* Build the message. */
            ssMessage << uint8_t(TYPES::SIGCHAIN);

            /* Check for subscription. */
            if(fSubscribe)
            {
                /* Set the flag. */
                nSubscriptions |=  SUBSCRIPTION::SIGCHAIN;

                /* Debug output. */
                debug::log(3, NODE, "SUBSCRIBING TO SIGCHAIN ", std::bitset<16>(nSubscriptions));
            }
            else
            {
                /* Debug output. */
                debug::log(3, NODE, "UNSUBSCRIBING FROM SIGCHAIN ", std::bitset<16>(nSubscriptions));
            }
        }

        /* Write the subscription packet. */
        WritePacket(NewMessage((fSubscribe ? ACTION::SUBSCRIBE : ACTION::UNSUBSCRIBE), ssMessage));
    }


    /* Unsubscribe from another node for notifications. */
    void TritiumNode::UnsubscribeAddress(const uint256_t& hashAddress)
    {
        /* Set the timestamp that we unsubscribed at. */
        nUnsubscribed = runtime::timestamp();

        /* Unsubscribe over the network. */
        SubscribeAddress(hashAddress, false);
    }


    /* Subscribe to another node for notifications. */
    void TritiumNode::SubscribeAddress(const uint256_t& hashAddress, bool fSubscribe)
    {
        /* Build subscription message. */
        DataStream ssMessage(SER_NETWORK, MIN_PROTO_VERSION);

        /* Build the message. */
        ssMessage << uint8_t(TYPES::NOTIFICATION) << hashAddress;

        /* Check for subscription. */
        if(fSubscribe)
        {
            /* Set the flag. */
            nSubscriptions |=  SUBSCRIPTION::REGISTER;

            /* Store the address subscribed to so that we can validate when the peer sends us notifications */
            setSubscriptions.insert(hashAddress);

            /* Debug output. */
            debug::log(3, NODE, "SUBSCRIBING TO NOTIFICATION ", std::bitset<16>(nSubscriptions));
        }
        else
        {
            /* Remove the address from the notifications vector for this user */
            setSubscriptions.erase(hashAddress);

            /* Debug output. */
            debug::log(3, NODE, "UNSUBSCRIBING FROM NOTIFICATION ", std::bitset<16>(nSubscriptions));
        }

        /* Write the subscription packet. */
        WritePacket(NewMessage((fSubscribe ? ACTION::SUBSCRIBE : ACTION::UNSUBSCRIBE), ssMessage));
    }


    /* Builds an Auth message for this node.*/
    DataStream TritiumNode::GetAuth(bool fAuth)
    {
        /* Build auth message. */
        DataStream ssMessage(SER_NETWORK, MIN_PROTO_VERSION);

        /* Get the hash genesis. */
        const uint256_t hashSigchain = TAO::API::Authentication::Caller(uint256_t(TAO::API::Authentication::SESSION::DEFAULT), false); //no parameter goes to default session

        /* Only send auth messages if the auth key has been cached */
        if(hashSigchain != 0)
        {
            /* Unlock sigchain to create new block. */
            //SecureString strPIN;
            //RECURSIVE(TAO::API::Authentication::Unlock(strPIN, TAO::Ledger::PinUnlock::NETWORK));

            /* Get an instance of our credentials. */
            //const auto& pCredentials =
            //    TAO::API::Authentication::Credentials(uint256_t(TAO::API::Authentication::SESSION::DEFAULT));

            /* Get our current network timestamps. */
            const uint64_t nTimestamp = runtime::unifiedtimestamp();
            ssMessage << hashSigchain << nTimestamp << SESSION_ID;

            /* Build a hash of our current message. */
            const uint256_t hashCheck =
                LLC::SK256(ssMessage.begin(), ssMessage.end());

            /* Build our public key and signature. */
            //std::vector<uint8_t> vchPubKey;
            //std::vector<uint8_t> vchSig;

            /* Sign our message now with our network key. */
            //pCredentials->Sign("network", hashCheck.GetBytes(), pCredentials->Key("network", 0, ), vchPubKey, vchSig);

            //ssMessage << vchPubKey;
            //ssMessage << vchSig;

            debug::log(0, FUNCTION, "SIGNING MESSAGE: ", hashSigchain.SubString(), " at timestamp ", nTimestamp);
        }

        return ssMessage;
    }


    /*  Authorize this node to the connected node */
    void TritiumNode::Auth(bool fAuth)
    {
        /* Get the auth message */
        DataStream ssMessage = GetAuth(fAuth);

        /* Check whether it is valid before sending it */
        if(ssMessage.size() > 0)
            WritePacket(NewMessage((fAuth ? ACTION::AUTH : ACTION::DEAUTH), ssMessage));
    }


    /* Checks if a node is subscribed to receive a notification. */
    const DataStream TritiumNode::RelayFilter(const uint16_t nMsg, const DataStream& ssData) const
    {
        /* The data stream to relay*/
        DataStream ssRelay(SER_NETWORK, MIN_PROTO_VERSION);

        /* Switch based on message type */
        switch(nMsg)
        {
            /* Filter notifications. */
            case ACTION::NOTIFY:
            {
                /* Build a response data stream. */
                while(!ssData.End())
                {
                    /* Get the first notify type. */
                    uint8_t nType = 0;
                    ssData >> nType;

                    /* Check for legacy or poolstake specifier. */
                    bool fLegacy = false;
                    if(nType == SPECIFIER::LEGACY)
                    {
                        /* Set specifiers. */
                        fLegacy    = (nType == SPECIFIER::LEGACY);

                        /* Go to next type in stream. */
                        ssData >> nType;
                    }

                    /* Switch based on type. */
                    switch(nType)
                    {
                        /* Check for block subscription. */
                        case TYPES::BLOCK:
                        {
                            /* Get the index. */
                            uint1024_t hashBlock;
                            ssData >> hashBlock;

                            /* Check subscription. */
                            if(nNotifications & SUBSCRIPTION::BLOCK)
                            {
                                /* Write block to stream. */
                                ssRelay << uint8_t(TYPES::BLOCK);
                                ssRelay << hashBlock;
                            }

                            break;
                        }


                        /* Check for transaction subscription. */
                        case TYPES::TRANSACTION:
                        {
                            /* Get the index. */
                            uint512_t hashTx;
                            ssData >> hashTx;

                            /* Check subscription. */
                            if(nNotifications & SUBSCRIPTION::TRANSACTION)
                            {
                                /* Check for legacy. */
                                if(fLegacy)
                                    ssRelay << uint8_t(SPECIFIER::LEGACY);

                                /* Write transaction to stream. */
                                ssRelay << uint8_t(TYPES::TRANSACTION);
                                ssRelay << hashTx;
                            }

                            break;
                        }


                        /* Check for height subscription. */
                        case TYPES::BESTHEIGHT:
                        {
                            /* Get the index. */
                            uint32_t nHeight;
                            ssData >> nHeight;

                            /* Check for legacy. */
                            if(fLegacy)
                            {
                                debug::warning(FUNCTION, "BESTHEIGHT cannot have legacy specifier");
                                break;
                            }

                            /* Check subscription. */
                            if(nNotifications & SUBSCRIPTION::BESTHEIGHT)
                            {
                                /* Write transaction to stream. */
                                ssRelay << uint8_t(TYPES::BESTHEIGHT);
                                ssRelay << nHeight;
                            }

                            break;
                        }


                        /* Check for checkpoint subscription. */
                        case TYPES::CHECKPOINT:
                        {
                            /* Get the index. */
                            uint1024_t hashCheck;
                            ssData >> hashCheck;

                            /* Check for legacy. */
                            if(fLegacy)
                            {
                                debug::error(FUNCTION, "CHECKPOINT cannot have legacy specifier");
                                continue;
                            }

                            /* Check subscription. */
                            if(nNotifications & SUBSCRIPTION::CHECKPOINT)
                            {
                                /* Write transaction to stream. */
                                ssRelay << uint8_t(TYPES::CHECKPOINT);
                                ssRelay << hashCheck;
                            }

                            break;
                        }


                        /* Check for best chain subscription. */
                        case TYPES::BESTCHAIN:
                        {
                            /* Get the index. */
                            uint1024_t hashBest;
                            ssData >> hashBest;

                            /* Check for legacy. */
                            if(fLegacy)
                            {
                                debug::error(FUNCTION, "BESTCHAIN cannot have legacy specifier");
                                continue;
                            }

                            /* Check subscription. */
                            if(nNotifications & SUBSCRIPTION::BESTCHAIN)
                            {
                                /* Write transaction to stream. */
                                ssRelay << uint8_t(TYPES::BESTCHAIN);
                                ssRelay << hashBest;
                            }

                            break;
                        }


                        /* Check for address subscription. */
                        case TYPES::ADDRESS:
                        {
                            /* Get the index. */
                            BaseAddress addr;
                            ssData >> addr;

                            /* Check for legacy. */
                            if(fLegacy)
                            {
                                debug::error(FUNCTION, "ADDRESS cannot have legacy specifier");
                                continue;
                            }

                            /* Check subscription. */
                            if(nNotifications & SUBSCRIPTION::ADDRESS)
                            {
                                /* Write transaction to stream. */
                                ssRelay << uint8_t(TYPES::ADDRESS);
                                ssRelay << addr;
                            }

                            break;
                        }


                        /* Check for sigchain subscription. */
                        case TYPES::SIGCHAIN:
                        {
                            /* Get the index. */
                            uint256_t hashSigchain = 0;
                            ssData >> hashSigchain;

                            /* Get the txid. */
                            uint512_t hashTx = 0;
                            ssData >> hashTx;

                            /* Check subscription. */
                            if(nNotifications & SUBSCRIPTION::SIGCHAIN)
                            {
                                /* Check for matching sigchain-id. */
                                if(hashSigchain != hashGenesis)
                                    break;

                                /* Check for legacy. */
                                if(fLegacy)
                                    ssRelay << uint8_t(SPECIFIER::LEGACY);

                                /* Write transaction to stream. */
                                ssRelay << uint8_t(TYPES::SIGCHAIN);
                                ssRelay << hashSigchain;
                                ssRelay << hashTx;
                            }

                            break;
                        }


                        /* Check for notification subscription. */
                        case TYPES::REGISTER:
                        {
                            /* Get the sig chain / register that the transaction relates to. */
                            uint256_t hashAddress = 0;
                            ssData >> hashAddress;

                            /* Get the txid. */
                            uint512_t hashTx = 0;
                            ssData >> hashTx;

                            /* Check for legacy. */
                            if(fLegacy)
                            {
                                debug::warning(FUNCTION, "REGISTER cannot have legacy specifier");
                                break;
                            }

                            /* Check subscription. */
                            if(nNotifications & SUBSCRIPTION::REGISTER)
                            {
                                /* Check that the address is one that has been subscribed to */
                                if(!setSubscriptions.count(hashAddress))
                                    break;

                                /* Write transaction to stream. */
                                ssRelay << uint8_t(TYPES::REGISTER);
                                ssRelay << hashAddress;
                                ssRelay << hashTx;
                            }

                            break;
                        }

                        /* Default catch (relay up to this point) */
                        default:
                        {
                            debug::error(FUNCTION, "Malformed binary stream");
                            return ssRelay;
                        }
                    }
                }

                break;
            }

            default:
            {
                /* default behaviour is to let the message be relayed */
                ssRelay = ssData;
                break;
            }
        }

        return ssRelay;
    }


    /* Determine whether a node is syncing. */
    bool TritiumNode::Syncing()
    {
        LOCK(SESSIONS_MUTEX);

        /* Check if sync session is active. */
        const uint64_t nSession = TAO::Ledger::nSyncSession.load();
        if(nSession == 0)
            return false;

        return mapSessions.count(nSession);
    }


    /* Get a node by connected session. */
    std::shared_ptr<TritiumNode> TritiumNode::GetNode(const uint64_t nSession)
    {
        /* Make a copy of our pair inside the critical section. */
        std::pair<uint32_t, uint32_t> pair;

        {
            LOCK(SESSIONS_MUTEX);

            /* Check for connected session. */
            static std::shared_ptr<TritiumNode> pNULL;
            if(!mapSessions.count(nSession))
                return pNULL;

            /* Get a reference of session. */
            pair = mapSessions[nSession];
        }

        return TRITIUM_SERVER->GetConnection(pair.first, pair.second);
    }




    TritiumNode::TxRequestResult TritiumNode::RequestTritiumTransaction(const uint512_t& hashTx)
    {
        /* Hold the lock through queueing so a fast reply cannot be checked
         * before the request is registered. */
        LOCK(m_txRespWindowMutex);
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(m_pendingTxRequests, [now](const auto& request) { return request.second.deadline <= now; });

        if(m_pendingTxRequests.count(hashTx))
            return TxRequestResult::PENDING;

        if(m_pendingTxRequests.size() >= MAX_PENDING_TX_REQUESTS_PER_PEER)
        {
            debug::log(2, NODE, "standalone transaction GET limit reached: ", hashTx.SubString());
            return TxRequestResult::DEFERRED;
        }

        if(!PushMessage(ACTION::GET, uint8_t(TYPES::TRANSACTION), hashTx))
        {
            debug::log(2, NODE, "standalone transaction GET could not be queued: ", hashTx.SubString());
            return TxRequestResult::DEFERRED;
        }

        m_pendingTxRequests.emplace(hashTx, PendingTxRequest{std::chrono::steady_clock::now()
            + std::chrono::seconds(TX_RESPONSE_WINDOW_GET_TTL_SECONDS), m_nBlockRequestId});
        return TxRequestResult::QUEUED;
    }


    bool TritiumNode::RequestBlockWithTransactions(const uint1024_t& hashBlock)
    {
        DataStream request(SER_NETWORK, MIN_PROTO_VERSION);
        request << uint8_t(SPECIFIER::TRANSACTIONS) << uint8_t(TYPES::BLOCK) << hashBlock;
        return QueueBlockResponseRequest(NewMessage(ACTION::GET, request), TxResponseKind::GET, hashBlock);
    }


    bool TritiumNode::RequestBlockBranch(const uint1024_t& hashLocator, const uint1024_t& hashStop)
    {
        const bool fClient = config::fClient.load();
        DataStream request(SER_NETWORK, MIN_PROTO_VERSION);
        request << uint8_t(fClient ? SPECIFIER::CLIENT : SPECIFIER::TRANSACTIONS)
                << uint8_t(TYPES::BLOCK) << uint8_t(TYPES::LOCATOR)
                << TAO::Ledger::Locator(hashLocator) << hashStop;
        const auto packet = NewMessage(ACTION::LIST, request);
        return fClient ? WritePacket(packet)
            : QueueBlockResponseRequest(packet, TxResponseKind::LIST, hashLocator, hashStop);
    }


    bool TritiumNode::QueueBlockResponseRequest(const MessagePacket& request, const TxResponseKind eKind,
                                               const uint1024_t& hashTarget, const uint1024_t& hashStop)
    {
        /* Commit the window in the same order as standalone GETs are queued. */
        LOCK(m_txRespWindowMutex);
        OldestBlockResponse(runtime::timestamp());
        if(eKind == TxResponseKind::GET
        && std::any_of(m_blockTxResponses.begin(), m_blockTxResponses.end(),
            [&hashTarget](const auto& response) {
                return IsMatchingTxResponseBlock(response.window, hashTarget);
            }))
        {
            debug::log(2, NODE, "block recovery GET already pending: ", hashTarget.SubString());
            return false;
        }

        if(m_blockTxResponses.size() >= MAX_BLOCK_TX_RESPONSES_PER_PEER)
        {
            ++m_nDeferredBlockWindowRequests;
            const auto now = std::chrono::steady_clock::now();
            if(now >= m_nextBlockWindowWarning)
            {
                debug::warning(NODE, "block response window limit reached; ",
                    m_nDeferredBlockWindowRequests, " recovery requests not queued (limit=",
                    MAX_BLOCK_TX_RESPONSES_PER_PEER, ")");
                m_nDeferredBlockWindowRequests = 0;
                m_nextBlockWindowWarning = now + std::chrono::seconds(30);
            }
            return false;
        }

        uint64_t nNonce;
        do
            nNonce = LLC::GetRand();
        while(nNonce == 0 || std::any_of(m_blockTxResponses.begin(), m_blockTxResponses.end(),
            [nNonce](const auto& response) { return response.nCompletionNonce == nNonce; }));

        /* TRIGGER applies to the next GET or LIST on the wire. Queue both frames together. */
        DataStream trigger(SER_NETWORK, MIN_PROTO_VERSION);
        trigger << nNonce;
        if(!WritePacketPair(NewMessage(TYPES::TRIGGER, trigger), request))
            return debug::error(NODE, "could not queue block request with transactions");

        const bool fList = eKind == TxResponseKind::LIST;
        const uint64_t nNow   = runtime::timestamp();
        const uint64_t nTTL   = fList
            ? TX_RESPONSE_WINDOW_LIST_TTL_SECONDS
            : TX_RESPONSE_WINDOW_GET_TTL_SECONDS;
        const uint32_t nMaxTx = fList
            ? TX_RESPONSE_WINDOW_LIST_MAX_TX
            : TX_RESPONSE_WINDOW_GET_MAX_TX;

        auto& response = m_blockTxResponses.emplace_back();
        response.nCompletionNonce = nNonce;
        response.window.nRequestId = m_nBlockRequestId;
        m_nBlockRequestId = response.window.Open(eKind, nNow, nTTL, nMaxTx, hashTarget, hashStop);

        debug::log(2, NODE, "tx-response-window opened: kind=",
            (eKind == TxResponseKind::LIST ? "LIST" : "GET"),
            " TTL=", nTTL, "s budget=", nMaxTx,
            " request=", m_nBlockRequestId,
            " target=", hashTarget.SubString(),
            " stop=", hashStop.SubString(),
            " session=", nCurrentSession);
        return true;
    }


    TxResponseWindow* TritiumNode::OldestBlockResponse(const uint64_t nNow)
    {
        std::erase_if(m_blockTxResponses, [nNow](const auto& response) { return response.window.IsExpired(nNow); });
        return m_blockTxResponses.empty() ? nullptr : &m_blockTxResponses.front().window;
    }


    void TritiumNode::CompleteBlockResponseWindow(const uint64_t nNonce)
    {
        if(nNonce == 0)
            return;

        LOCK(m_txRespWindowMutex);
        std::erase_if(m_blockTxResponses,
            [nNonce](const auto& response) { return response.nCompletionNonce == nNonce; });
    }


    void TritiumNode::CompleteBlockResponse(const uint1024_t& hashBlock,
                                           const TAO::Ledger::Transaction* producer, const uint8_t nStatus)
    {
        LOCK(m_txRespWindowMutex);
        OldestBlockResponse(runtime::timestamp());
        auto matchingGet = m_blockTxResponses.begin();
        for(; matchingGet != m_blockTxResponses.end() && matchingGet->window.eKind == TxResponseKind::GET; ++matchingGet)
            if(IsMatchingTxResponseBlock(matchingGet->window, hashBlock))
                break;
        const bool fMatchingGet = matchingGet != m_blockTxResponses.end()
            && IsMatchingTxResponseBlock(matchingGet->window, hashBlock);

        /* An orphan or incomplete block may return before its producer is validated. */
        if(producer && !m_pendingTxRequests.empty()
        && (nStatus & (TAO::Ledger::PROCESS::ACCEPTED | TAO::Ledger::PROCESS::DUPLICATE)))
        {
            const auto hashProducer = producer->GetHash();
            const auto request = m_pendingTxRequests.find(hashProducer);
            if(request != m_pendingTxRequests.end() && request->second.deadline > std::chrono::steady_clock::now())
            {
                /* An earlier LIST may contain this block even when an unrelated GET precedes it. */
                const bool fBlockFirst = matchingGet != m_blockTxResponses.end()
                    && matchingGet->window.nRequestId <= request->second.nBlockRequestId;
                if(!fBlockFirst)
                {
                    /* Duplicate suppression can skip validation of the received producer. */
                    TAO::Ledger::BlockState state;
                    if(!(nStatus & TAO::Ledger::PROCESS::DUPLICATE)
                    || (LLD::Ledger->ReadBlock(hashBlock, state) && !state.vtx.empty()
                        && state.vtx.back() == std::make_pair(uint8_t(TAO::Ledger::TRANSACTION::TRITIUM), hashProducer)))
                    {
                        m_pendingTxRequests.erase(request);
                        return;
                    }
                }
            }
        }

        if(fMatchingGet)
            m_blockTxResponses.erase(matchingGet);
    }


    /* Push a block to tritium connection based on specifier. */
    void TritiumNode::PushBlock(const uint8_t nSpecifier, const TAO::Ledger::BlockState& state)
    {
        /* Handle for a client block header. */
        if(nSpecifier == SPECIFIER::CLIENT)
        {
            /* Build the client block from state. */
            TAO::Ledger::ClientBlock block(state);

            /* Push message in response. */
            PushMessage(TYPES::BLOCK, uint8_t(SPECIFIER::CLIENT), block);
        }
        else
        {
            /* Check for version to send correct type */
            if(state.nVersion < 7)
            {
                /* Build the legacy block from state. */
                Legacy::LegacyBlock block(state);

                /* Push message in response. */
                PushMessage(TYPES::BLOCK, uint8_t(SPECIFIER::LEGACY), block);
            }
            else
            {
                /* Build the legacy block from state. */
                TAO::Ledger::TritiumBlock block(state);

                /* Check for transactions. */
                if(nSpecifier == SPECIFIER::TRANSACTIONS)
                {
                    /* Loop through transactions. */
                    for(const auto& proof : block.vtx)
                    {
                        /* Basic checks for legacy transactions. */
                        if(proof.first == TAO::Ledger::TRANSACTION::LEGACY)
                        {
                            /* Check the memory pool. */
                            Legacy::Transaction tx;
                            if(!LLD::Legacy->ReadTx(proof.second, tx, TAO::Ledger::FLAGS::MEMPOOL))
                                continue;

                            /* Push message of transaction. */
                            PushMessage(TYPES::TRANSACTION, uint8_t(SPECIFIER::LEGACY), tx);
                        }

                        /* Basic checks for tritium transactions. */
                        else if(proof.first == TAO::Ledger::TRANSACTION::TRITIUM)
                        {
                            /* Check the memory pool. */
                            TAO::Ledger::Transaction tx;
                            if(!LLD::Ledger->ReadTx(proof.second, tx, TAO::Ledger::FLAGS::MEMPOOL))
                                continue;


                            /* Push message of transaction. */
                            PushMessage(TYPES::TRANSACTION, uint8_t(SPECIFIER::TRITIUM), tx);
                        }
                    }
                }

                /* Push message in response. */
                PushMessage(TYPES::BLOCK, uint8_t(SPECIFIER::TRITIUM), block);
            }
        }
    }


    /* Helper function to switch the nodes on sync. */
    void TritiumNode::SwitchNode()
    {
        constexpr uint32_t SWITCH_NODE_MAX_RETRIES = 3;
        constexpr uint32_t SWITCH_NODE_RETRY_DELAY_SECONDS = 3;
        const uint64_t nOriginalSession = TAO::Ledger::nSyncSession.load();

        const auto sleepBeforeRetry = [](const uint32_t nAttempt, const uint32_t nMaxRetries, const uint32_t nRetryDelaySeconds)
        {
            if(nAttempt + 1 < nMaxRetries)
                runtime::sleep(nRetryDelaySeconds * 1000);
        };

        for(uint32_t nAttempt = 0; nAttempt < SWITCH_NODE_MAX_RETRIES; ++nAttempt)
        {
            if(fSynchronized.load())
                return;
            /* Track our current sync session so we can exclude it when selecting
             * the next peer. */
            std::optional<std::pair<uint32_t, uint32_t>> pairSession;
            const uint64_t nSyncSession = TAO::Ledger::nSyncSession.load();
            if(nSyncSession != 0 && nSyncSession != nOriginalSession)
                return;

            if(nSyncSession != 0)
            { LOCK(SESSIONS_MUTEX);

                const auto it = mapSessions.find(nSyncSession);
                if(it != mapSessions.end())
                    pairSession = it->second;
                else
                {
                    debug::warning(FUNCTION, "Sync session ", nSyncSession, " missing from session map; selecting a new peer");
                    uint64_t expected = nSyncSession;
                    if(!TAO::Ledger::nSyncSession.compare_exchange_strong(expected, 0))
                        return;
                }
            }

            /* Normal case of asking for a getblocks inventory message. */
            std::shared_ptr<TritiumNode> pnode = pairSession ? TRITIUM_SERVER->GetConnection(*pairSession)
                                                            : TRITIUM_SERVER->GetConnection();
            if(pnode == nullptr)
            {
                sleepBeforeRetry(nAttempt, SWITCH_NODE_MAX_RETRIES, SWITCH_NODE_RETRY_DELAY_SECONDS);
                continue;
            }

            try
            {
                if(pairSession)
                {
                    /* Get the current sync node. */
                    std::shared_ptr<TritiumNode> pcurrent =
                        TRITIUM_SERVER->GetConnection(pairSession->first, pairSession->second);

                    /* Make sure this is an active connection. */
                    if(pcurrent)
                        pcurrent->Unsubscribe(SUBSCRIPTION::LASTINDEX | SUBSCRIPTION::BESTCHAIN);
                }

                /* Initiate the sync */
                pnode->Sync(pairSession ? nSyncSession : 0);

                return;
            }
            catch(const std::exception& e)
            {
                debug::error(FUNCTION, e.what());
                uint64_t expected = pnode->nCurrentSession;
                if(!TAO::Ledger::nSyncSession.compare_exchange_strong(expected, 0))
                    return;

                sleepBeforeRetry(nAttempt, SWITCH_NODE_MAX_RETRIES, SWITCH_NODE_RETRY_DELAY_SECONDS);
            }
        }

        /* Reset the current sync node. */
        uint64_t expected = nOriginalSession;
        if(!TAO::Ledger::nSyncSession.compare_exchange_strong(expected, 0))
            return;

        if(TRITIUM_SERVER && TRITIUM_SERVER->GetAddressManager()
           && !config::GetBoolArg("-nodns") && !config::HasArg("-connect")
           && !config::HasArg("-addnode"))
        {
            debug::log(0, FUNCTION, "No sync nodes available; requesting peer recovery");
            TRITIUM_SERVER->RequestPeerRecovery();
        }
        else
        {
            debug::log(0, FUNCTION, "No sync nodes available, reconnecting in 15 seconds");
            runtime::sleep(15000);
            LLP::MakeConnections(TRITIUM_SERVER);
        }
    }


    bool TritiumNode::TryFinalizeSync()
    {
        if(config::fShutdown.load() || fSynchronized.load() || nCurrentSession == 0
        || TAO::Ledger::nSyncSession.load() != nCurrentSession
        || !m_peerBestRetry.Fresh(PeerBestRetry::Clock::now(),
            TAO::Ledger::ChainState::MiningPeerTracker::MAX_AGE))
            return false;

        /* Match Sync's session publication and a stable committed local tip.
         * No mining policy is allowed to change this validation/sync flag. */
        {
            LOCK(TAO::Ledger::PROCESSING_MUTEX);
            std::lock_guard<std::mutex> sessionsLock(SESSIONS_MUTEX);
            const auto best = TAO::Ledger::ChainState::tStateBest.load();
            uint32_t height = 0;
            if(fSynchronized.load() || TAO::Ledger::nSyncSession.load() != nCurrentSession
            || !TAO::Ledger::ChainState::FreshPeerHeight(this, height)
            || best.IsNull() || height != best.nHeight || height != nCurrentHeight
            || best.GetHash() != hashBestChain
            || !TAO::Ledger::IsBestChainSynchronized(hashBestChain)
            || !CanFinalizeSyncFromPeer(height))
                return false;
            uint64_t expected = nCurrentSession;
            if(!TAO::Ledger::nSyncSession.compare_exchange_strong(expected, 0))
                return false;
            fSynchronized.store(true);
        }
        Unsubscribe(SUBSCRIPTION::LASTINDEX);
        debug::log(0, NODE, "Synchronization COMPLETE at ", hashBestChain.SubString());
        return true;
    }

    /* Initiates a chain synchronization from the peer. */
    void TritiumNode::Sync()
    {
        Sync(0);
    }


    void TritiumNode::Sync(uint64_t nExpectedSession)
    {
        debug::log(0, NODE, "New sync address set ", std::hex, nCurrentSession, ", syncing from ", TAO::Ledger::ChainState::hashBestChain.load().SubString());

        /* Set the sync session-id. */
        {
            LOCK(SESSIONS_MUTEX);
            if(fSynchronized.load() || nCurrentSession == 0
            || TAO::Ledger::nSyncSession.load() != nExpectedSession)
                return;
            TAO::Ledger::nSyncSession.store(nCurrentSession);
        }

        /* Reset last time received. */
        nLastTimeReceived.store(runtime::timestamp());

        /* Cache the height at the start of the sync */
        if(nSyncStart.load() == 0)
            nSyncStart.store(TAO::Ledger::ChainState::tStateBest.load().nHeight);

        /* Make sure the sync timer is stopped.  We don't start this until we receive our first sync block*/
        SYNCTIMER.Stop();

        /* Subscribe to this node. */
        Subscribe(SUBSCRIPTION::LASTINDEX | SUBSCRIPTION::BESTCHAIN | SUBSCRIPTION::BESTHEIGHT);

        /* Ask for list of blocks if this is current sync node. */
        PushMessage(ACTION::LIST,
            config::fClient.load() ? uint8_t(SPECIFIER::CLIENT) : uint8_t(SPECIFIER::SYNC),
            uint8_t(TYPES::BLOCK),
            uint8_t(TYPES::LOCATOR),
            TAO::Ledger::Locator(TAO::Ledger::ChainState::hashBestChain.load()),
            uint1024_t(0)
        );
    }
}
