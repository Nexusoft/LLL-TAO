/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#include <LLC/include/random.h>

#include <LLP/include/global.h>
#include <LLP/include/graceful_shutdown.h>
#include <LLP/include/mining_config.h>
#include <LLP/include/mining_noise_socket.h>
#include <LLP/include/mining_server_factory.h>
#include <LLP/include/miner_push_dispatcher.h>
#include <LLP/include/template_prewarmer.h>
#include <LLP/include/network.h>
#include <LLP/include/falcon_auth.h>
#include <LLP/include/colin_mining_agent.h>

#include <TAO/API/include/global.h>

#include <TAO/API/types/authentication.h>
#include <TAO/API/types/indexing.h>

#include <TAO/Ledger/include/process.h>

#include <memory>



namespace LLP
{
    /* Track our hostname so we don't have to call system every request. */
    std::string strHostname;

    /* Non-owning aliases for the runtime-owned LLP server registry. */
    Server<TritiumNode>* TRITIUM_SERVER = nullptr;
    Server<LookupNode>*  LOOKUP_SERVER = nullptr;
    Server<TimeNode>*    TIME_SERVER = nullptr;
    Server<APINode>*     API_SERVER = nullptr;
    Server<FileNode>*    FILE_SERVER = nullptr;
    Server<RPCNode>*     RPC_SERVER = nullptr;
    Server<Miner>*       MINING_SERVER = nullptr;
    Server<StatelessMinerConnection>* STATELESS_MINER_SERVER = nullptr;


    /* Current session identifier. */
    const uint64_t SESSION_ID = LLC::GetRand();


    namespace
    {
        struct ServerRegistry
        {
            std::unique_ptr<Server<TritiumNode>> tritium;
            std::unique_ptr<Server<LookupNode>> lookup;
            std::unique_ptr<Server<TimeNode>> time;
            std::unique_ptr<Server<APINode>> api;
            std::unique_ptr<Server<FileNode>> file;
            std::unique_ptr<Server<RPCNode>> rpc;
            std::unique_ptr<Server<Miner>> legacy_mining;
            std::unique_ptr<Server<StatelessMinerConnection>> stateless_mining;

            void SyncAliases() const
            {
                TRITIUM_SERVER = tritium.get();
                LOOKUP_SERVER = lookup.get();
                TIME_SERVER = time.get();
                API_SERVER = api.get();
                FILE_SERVER = file.get();
                RPC_SERVER = rpc.get();
                MINING_SERVER = legacy_mining.get();
                STATELESS_MINER_SERVER = stateless_mining.get();
            }

            void Reset()
            {
                /* Preserve LLP teardown ordering: lightweight ancillary lanes first,
                 * then externally facing services, and finally the core P2P servers.
                 * This keeps mining/API/RPC teardown from outliving the Tritium/lookup
                 * backbone they depend on during shutdown. */
                time.reset();
                legacy_mining.reset();
                stateless_mining.reset();
                api.reset();
                file.reset();
                rpc.reset();
                tritium.reset();
                lookup.reset();

                SyncAliases();
            }
        };


        class Runtime
        {
        public:
            bool Initialize();
            void CloseListening();
            void OpenListening();
            void Release();
            void Shutdown();

        private:
            void GracefulDisconnectAllMiners();

            ServerRegistry servers;
        };


        Runtime& GetRuntime()
        {
            static Runtime runtime;
            return runtime;
        }
    }


    /*  Initialize the LLP. */
    bool Runtime::Initialize()
    {
        servers.Reset();

        fManagersStarting.store(true);
        struct ReleaseManagerStart
        {
            ~ReleaseManagerStart() { fManagersStarting.store(false); }
        } releaseManagerStart;

        if(config::GetBoolArg("-miningnoise", false))
        {
            if(!config::GetBoolArg("-mining", false) || config::fClient.load())
                return debug::error(FUNCTION, "-miningnoise requires -mining=1 on a full node");
            if(config::GetBoolArg("-miningssl", false) || config::GetBoolArg("-miningsslrequired", false))
                return debug::error(FUNCTION, "Select either -miningnoise or the operator-configured mining TLS mode");
            if(!MiningNoiseSocket::Supported())
                return debug::error(FUNCTION, "This binary does not support mining Noise; build with MINING_NOISE=1 on Linux");
            const int error = MiningNoiseSocket::Initialize(config::GetDataDir());
            if(error != 0)
                return debug::error(FUNCTION, "Unable to load or create the mining Noise identity (error ", -error, ")");
            debug::log(0, "Mining Noise enabled on the mining listeners (plaintext mining disabled)");
        }

        /* Initialize the underlying network resources such as sockets, etc */
        if(!NetworkInitialize())
            return debug::error(FUNCTION, "NetworkInitialize: Failed initializing network resources.");

        if(!PeerTLS::Initialize())
            return false;

        /* Get our current hostname. */
        char chHostname[128];
        gethostname(chHostname, sizeof(chHostname));
        strHostname = std::string(chHostname);

        /* Initialize API Pointers. */
        TAO::API::Initialize();

        /* Initialize Falcon Auth for mining authentication. */
        FalconAuth::Initialize();

        /* Start the async push-notification worker thread.
         * Must be started before any blocks are accepted so that EnqueuePushEvent()
         * routes events to the worker rather than falling back to sync dispatch. */
        MinerPushDispatcher::StartPushWorker();

        /* Start the mining template prewarmer thread.
         * Warms the per-channel template cache on every chain tip advance for
         * each recently seen (channel, reward) tuple so the first PUSH→
         * BLOCK_DATA worker call after a tip change hits a hot producer and
         * skips the multi-hundred-millisecond signing path. */
        MiningTemplatePrewarmer::Instance().Start();


        /* TIME_SERVER instance */
        {
            /* Check if we need to enable listeners. */
            const bool fServer =
                (config::GetBoolArg(std::string("-unified"), false) && !config::fClient.load());

            /* Generate our config object and use correct settings. */
            LLP::Config CONFIG     = LLP::Config(GetTimePort());
            CONFIG.ENABLE_LISTEN   = fServer;
            CONFIG.ENABLE_UPNP     = fServer;
            CONFIG.ENABLE_METERS   = false;
            CONFIG.ENABLE_DDOS     = true;
            CONFIG.ENABLE_MANAGER  = true;
            CONFIG.ENABLE_SSL      = false;
            CONFIG.ENABLE_REMOTE   = fServer;
            CONFIG.REQUIRE_SSL     = false;
            CONFIG.PORT_SSL        = 0; //TODO: this is disabled until SSL code can be refactored
            CONFIG.MAX_INCOMING    = fServer ? static_cast<uint32_t>(config::GetArg(std::string("-maxincoming"), 84)) : 0;
            CONFIG.MAX_CONNECTIONS = fServer ? static_cast<uint32_t>(config::GetArg(std::string("-maxconnections"), 100)) : 8;
            CONFIG.MAX_THREADS     = fServer ? 8 : 1;
            CONFIG.DDOS_CSCORE     = 1;
            CONFIG.DDOS_RSCORE     = 10;
            CONFIG.DDOS_TIMESPAN   = 10;
            CONFIG.MANAGER_SLEEP   = 60000; //default: 60 second connection attempts
            CONFIG.SOCKET_TIMEOUT  = 10;

            /* Create the server instance. */
            servers.time = std::make_unique<Server<TimeNode>>(CONFIG);
        }


        /* LOOKUP_SERVER instance */
        if(config::GetBoolArg(std::string("-lookup"), true) || config::fClient.load())
        {
            /* Generate our config object and use correct settings. */
            LLP::Config CONFIG     = LLP::Config(GetLookupPort());
            CONFIG.ENABLE_LISTEN   = //we only listen if we have the valid indexes created
                (!config::fClient.load() && config::GetBoolArg(std::string("-listen"), true) && config::fIndexProofs.load() && config::fIndexRegister.load());

            CONFIG.ENABLE_METERS   = false;
            CONFIG.ENABLE_UPNP     = CONFIG.ENABLE_LISTEN;
            CONFIG.ENABLE_DDOS     = true;
            CONFIG.ENABLE_MANAGER  = false;
            CONFIG.ENABLE_SSL      = false;
            CONFIG.ENABLE_REMOTE   = CONFIG.ENABLE_LISTEN;
            CONFIG.REQUIRE_SSL     = false;
            CONFIG.PORT_SSL        = 0; //TODO: this is disabled until SSL code can be refactored
            CONFIG.MAX_INCOMING    = 128;
            CONFIG.MAX_CONNECTIONS = 128;
            CONFIG.MAX_THREADS     = config::GetArg(std::string("-lookupthreads"), 4);
            CONFIG.DDOS_CSCORE     = config::GetArg(std::string("-lookupcscore"), 1);
            CONFIG.DDOS_RSCORE     = config::GetArg(std::string("-lookuprscore"), 50);
            CONFIG.DDOS_TIMESPAN   = config::GetArg(std::string("-lookuptimespan"), 10);
            CONFIG.MANAGER_SLEEP   = 0; //this is disabled
            CONFIG.SOCKET_TIMEOUT  = config::GetArg(std::string("-lookuptimeout"), 30);

            /* Create the server instance. */
            servers.lookup = std::make_unique<Server<LookupNode>>(CONFIG);
        }


        /* TRITIUM_SERVER instance */
        {
            /* Generate our config object and use correct settings. */
            LLP::Config CONFIG     = LLP::Config(GetDefaultPort());
            CONFIG.ENABLE_LISTEN   = config::GetBoolArg(std::string("-listen"), (config::fClient.load() ? false : true));
            CONFIG.ENABLE_UPNP     = true; //we want UPNP for main tritium protocol
            CONFIG.ENABLE_METERS   = config::GetBoolArg(std::string("-meters"), false);
            CONFIG.ENABLE_DDOS     = config::GetBoolArg(std::string("-ddos"), false);
            CONFIG.ENABLE_MANAGER  = config::GetBoolArg(std::string("-manager"), true);
            CONFIG.ENABLE_SSL      = config::GetBoolArg(std::string("-ssl"), false);
            CONFIG.ENABLE_REMOTE   = true;
            CONFIG.REQUIRE_SSL     = config::GetBoolArg(std::string("-sslrequired"), false);
            CONFIG.PORT_SSL        = 0; //TODO: this is disabled until SSL code can be refactored
            if(PeerTLS::Enabled())
            {
                CONFIG.ENABLE_SSL = true;
                CONFIG.REQUIRE_SSL = PeerTLS::Required();
                CONFIG.PORT_SSL = PeerTLS::ListenPort();
                if(config::GetBoolArg("-p2ptlslocal"))
                {
                    CONFIG.ENABLE_REMOTE = false;
                    CONFIG.ENABLE_UPNP = false;
                }
            }
            CONFIG.MAX_INCOMING    = config::GetArg(std::string("-maxincoming"), 84);
            CONFIG.MAX_CONNECTIONS = config::GetArg(std::string("-maxconnections"), 100);
            CONFIG.MAX_THREADS     = config::GetArg(std::string("-threads"), 4);
            CONFIG.DDOS_CSCORE     = config::GetArg(std::string("-cscore"), 1);
            CONFIG.DDOS_RSCORE     = config::GetArg(std::string("-rscore"), 2000);
            CONFIG.DDOS_TIMESPAN   = config::GetArg(std::string("-timespan"), 20);
            CONFIG.MANAGER_SLEEP   = 1000; //default: 1 second connection attempts
            CONFIG.SOCKET_TIMEOUT  = config::GetArg(std::string("-timeout"), 120);

            /* Create the server instance. */
            servers.tritium = std::make_unique<Server<TritiumNode>>(CONFIG);
        }


        /* FILE_SERVER instance */
        if(config::fFileServer.load())
        {
            /* Generate our config object and use correct settings. */
            LLP::Config CONFIG     = LLP::Config(80); //default http uses port 80
            CONFIG.ENABLE_LISTEN   = true;
            CONFIG.ENABLE_UPNP     = true; //we want UPNP for main fileserver protocol
            CONFIG.ENABLE_METERS   = config::GetBoolArg(std::string("-httpmeters"), false);
            CONFIG.ENABLE_DDOS     = true;
            CONFIG.ENABLE_MANAGER  = false;
            CONFIG.ENABLE_SSL      = config::GetBoolArg(std::string("-httpssl"));
            CONFIG.ENABLE_REMOTE   = config::GetBoolArg(std::string("-httpremote"), true);
            CONFIG.REQUIRE_SSL     = config::GetBoolArg(std::string("-httpsslrequired"), false);
            CONFIG.PORT_SSL        = 443; //default https uses port 443
            CONFIG.MAX_INCOMING    = 128;
            CONFIG.MAX_CONNECTIONS = 128;
            CONFIG.MAX_THREADS     = config::GetArg(std::string("-httpthreads"), 8);
            CONFIG.DDOS_CSCORE     = config::GetArg(std::string("-httpcscore"), 5);
            CONFIG.DDOS_RSCORE     = config::GetArg(std::string("-httprscore"), 5);
            CONFIG.DDOS_TIMESPAN   = config::GetArg(std::string("-httptimespan"), 60);
            CONFIG.MANAGER_SLEEP   = 0; //this is disabled
            CONFIG.SOCKET_TIMEOUT  = config::GetArg(std::string("-httptimeout"), 30);

            /* Create the server instance. */
            servers.file = std::make_unique<Server<FileNode>>(CONFIG);

            /* We want to post a notice if this parameter is enabled. */
            debug::notice("HTTP SERVER ENABLED: you have set -fileroot=<directory> parameter, listening on port 80.");
        }


        /* API_SERVER instance */
        if((config::HasArg("-apiuser") && config::HasArg("-apipassword")) || !config::GetBoolArg("-apiauth", true))
        {
            /* Generate our config object and use correct settings. */
            LLP::Config CONFIG     = LLP::Config(GetAPIPort());
            CONFIG.ENABLE_LISTEN   = true;
            CONFIG.ENABLE_UPNP     = false;
            CONFIG.ENABLE_METERS   = config::GetBoolArg(std::string("-apimeters"), false);
            CONFIG.ENABLE_DDOS     = config::GetBoolArg(std::string("-apiddos"), true);
            CONFIG.ENABLE_MANAGER  = false;
            CONFIG.ENABLE_SSL      = config::GetBoolArg(std::string("-apissl"));
            CONFIG.ENABLE_REMOTE   = config::GetBoolArg(std::string("-apiremote"), false);
            CONFIG.REQUIRE_SSL     = config::GetBoolArg(std::string("-apisslrequired"), false);
            CONFIG.PORT_SSL        = GetAPIPort(true); //switch API port based on boolean argument
            CONFIG.MAX_INCOMING    = 128;
            CONFIG.MAX_CONNECTIONS = 128;
            CONFIG.MAX_THREADS     = config::GetArg(std::string("-apithreads"), 8);
            CONFIG.DDOS_CSCORE     = config::GetArg(std::string("-apicscore"), 5);
            CONFIG.DDOS_RSCORE     = config::GetArg(std::string("-apirscore"), 5);
            CONFIG.DDOS_TIMESPAN   = config::GetArg(std::string("-apitimespan"), 60);
            CONFIG.MANAGER_SLEEP   = 0; //this is disabled
            CONFIG.SOCKET_TIMEOUT  = config::GetArg(std::string("-apitimeout"), 30);

            /* Create the server instance. */
            servers.api = std::make_unique<Server<APINode>>(CONFIG);
        }
        else
        {
            /* Output our new warning message if the API was disabled. */
            debug::notice(ANSI_COLOR_BRIGHT_RED, "API SERVER DISABLED", ANSI_COLOR_RESET);
            debug::notice(ANSI_COLOR_BRIGHT_YELLOW, "You must set apiuser=<user> and apipassword=<password> configuration.", ANSI_COLOR_RESET);
            debug::notice(ANSI_COLOR_BRIGHT_YELLOW, "If you intend to run the API server without authenticating, set apiauth=0", ANSI_COLOR_RESET);
        }


        /* RPC_SERVER instance */
        #ifndef NO_WALLET
        if(config::HasArg("-rpcuser") && config::HasArg("-rpcpassword"))
        {
            /* Generate our config object and use correct settings. */
            LLP::Config CONFIG     = LLP::Config(GetRPCPort());
            CONFIG.ENABLE_LISTEN   = true;
            CONFIG.ENABLE_UPNP     = false;
            CONFIG.ENABLE_METERS   = config::GetBoolArg(std::string("-rpcmeters"), false);
            CONFIG.ENABLE_DDOS     = true;
            CONFIG.ENABLE_MANAGER  = false;
            CONFIG.ENABLE_SSL      = config::GetBoolArg(std::string("-rpcssl"));
            CONFIG.ENABLE_REMOTE   = config::GetBoolArg(std::string("-rpcremote"), false);
            CONFIG.REQUIRE_SSL     = config::GetBoolArg(std::string("-rpcsslrequired"), false);
            CONFIG.PORT_SSL        = 0; //TODO: this is disabled until SSL code can be refactored
            CONFIG.MAX_INCOMING    = 128;
            CONFIG.MAX_CONNECTIONS = 128;
            CONFIG.MAX_THREADS     = config::GetArg(std::string("-rpcthreads"), 4);
            CONFIG.DDOS_CSCORE     = config::GetArg(std::string("-rpccscore"), 5);
            CONFIG.DDOS_RSCORE     = config::GetArg(std::string("-rpcrscore"), 5);
            CONFIG.DDOS_TIMESPAN   = config::GetArg(std::string("-rpctimespan"), 60);
            CONFIG.MANAGER_SLEEP   = 0; //this is disabled
            CONFIG.SOCKET_TIMEOUT  = 30;

            /* Create the server instance. */
            servers.rpc = std::make_unique<Server<RPCNode>>(CONFIG);
        }
        else
        {
            /* Output our new warning message if the API was disabled. */
            debug::log(0, ANSI_COLOR_BRIGHT_RED, "RPC SERVER DISABLED", ANSI_COLOR_RESET);
            debug::log(0, ANSI_COLOR_BRIGHT_YELLOW, "You must set rpcuser=<user> and rpcpassword=<password> configuration.", ANSI_COLOR_RESET);
        }
        #endif


        /* STATELESS_MINER_SERVER instance - Phase 2 Stateless Miner LLP */
        /* This server repurposes miningport as the canonical stateless miner LLP port */
        if(config::GetBoolArg(std::string("-mining"), false) && !config::fClient.load())
        {
            /* Load and validate mining configuration before starting server */
            if(!LoadMiningConfig())
            {
                debug::error(FUNCTION, "Mining configuration validation failed - mining server will not start");
                debug::error(FUNCTION, "Please ensure miningpubkey is configured in nexus.conf");
            }
            else
            {
                /* Generate unified config via MiningServerFactory for stateless lane */
                LLP::Config CONFIG = MiningServerFactory::BuildConfig(
                    MiningServerFactory::Lane::STATELESS);

                /* Create the Phase 2 stateless miner server instance. */
                servers.stateless_mining = std::make_unique<Server<StatelessMinerConnection>>(CONFIG);

                debug::log(0, FUNCTION, "Phase 2 Stateless Miner LLP server started on port ", GetMiningPort());

                if(config::GetBoolArg(std::string("-miningssl"), false))
                {
                    if(config::GetBoolArg(std::string("-miningsslrequired"), false))
                        debug::log(0, FUNCTION, "Stateless Miner SSL listener on port ", GetMiningSSLPort(), " (plaintext suppressed)");
                    else
                        debug::log(0, FUNCTION, "Stateless Miner SSL listener on port ", GetMiningSSLPort(), " (plaintext also open on port ", GetMiningPort(), ")");
                }
            }
        }

        /* MINING_SERVER instance - Legacy hybrid stateful/stateless miner (optional) */
        /* This can be enabled on a different port if needed for backward compatibility */
        /* With -mining=1, legacy server now starts by default unless explicitly disabled */
        if(config::GetBoolArg(std::string("-mining"), false) &&
           !config::fClient.load())
        {
            /* Check if legacy mining port is explicitly disabled (set to 0) */
            uint16_t nLegacyPort = GetLegacyMiningPort();
            if(nLegacyPort != 0)
            {
                /* Generate unified config via MiningServerFactory for legacy lane */
                LLP::Config LEGACY_CONFIG = MiningServerFactory::BuildConfig(
                    MiningServerFactory::Lane::LEGACY);

                /* Create the legacy miner server instance. */
                servers.legacy_mining = std::make_unique<Server<Miner>>(LEGACY_CONFIG);

                debug::log(0, FUNCTION, "Legacy Mining LLP server started on port ", nLegacyPort);

                if(config::GetBoolArg(std::string("-miningssl"), false))
                {
                    if(config::GetBoolArg(std::string("-miningsslrequired"), false))
                        debug::log(0, FUNCTION, "Legacy Miner SSL listener on port ", GetLegacyMiningSSLPort(), " (plaintext suppressed)");
                    else
                        debug::log(0, FUNCTION, "Legacy Miner SSL listener on port ", GetLegacyMiningSSLPort(), " (plaintext also open on port ", nLegacyPort, ")");
                }
            }
            else
            {
                debug::log(0, FUNCTION, "Legacy Mining LLP server disabled (port set to 0)");
            }
        }

        servers.SyncAliases();
        fManagersStarting.store(false);

        return true;
    }


    /* Closes the listening sockets on all running servers. */
    void Runtime::CloseListening()
    {
        /* Release any triggers we have waiting. */
        Release();

        /* Set global system into suspended state. */
        config::fSuspended.store(true);

        debug::log(0, FUNCTION, "Closing LLP Listeners");

        /* Set our protocol into suspended state. */
        config::fSuspendProtocol.store(true);

        /* Close sockets for the lookup server and its subsystems. */
        CloseSockets<LookupNode>(servers.lookup.get());

        /* Close sockets for the tritium server and its subsystems. */
        CloseSockets<TritiumNode>(servers.tritium.get());

        /* Close sockets for the time server and its subsystems. */
        CloseSockets<TimeNode>(servers.time.get());

        /* Close sockets for the core API server and its subsystems. */
        CloseSockets<APINode>(servers.api.get());

        /* Close sockets for the file server and its subsystems. */
        CloseSockets<FileNode>(servers.file.get());

        /* Close sockets for the RPC server and its subsystems. */
        CloseSockets<RPCNode>(servers.rpc.get());

        /* Close sockets for the mining server and its subsystems. */
        CloseSockets<Miner>(servers.legacy_mining.get());

        /* Close sockets for the stateless miner server and its subsystems. */
        CloseSockets<StatelessMinerConnection>(servers.stateless_mining.get());

    }


    /* Restarts the listening sockets on all running servers. */
    void Runtime::OpenListening()
    {
        /* Initialize the logging file stream. */
        if(!debug::ssFile.is_open())
            debug::ssFile.open(debug::log_path(0), std::ios::app | std::ios::out);

        /* Log that we are opening our listeners back up. */
        debug::log(0, FUNCTION, "Opening LLP Listeners");

        /* Open sockets for the core API server and its subsystems. */
        LLP::OpenListening<APINode>(servers.api.get());

        /* Open sockets for the file server and its subsystems. */
        LLP::OpenListening<FileNode>(servers.file.get());

        /* Open sockets for the lookup server and its subsystems. */
        LLP::OpenListening<LookupNode>(servers.lookup.get());

        /* Open sockets for the tritium server and its subsystems. */
        LLP::OpenListening<TritiumNode>(servers.tritium.get());

        /* Open sockets for the time server and its subsystems. */
        LLP::OpenListening<TimeNode>(servers.time.get());

        /* Open sockets for the RPC server and its subsystems. */
        LLP::OpenListening<RPCNode>(servers.rpc.get());

        /* Open sockets for the mining server and its subsystems. */
        LLP::OpenListening<Miner>(servers.legacy_mining.get());

        /* Open sockets for the stateless miner server and its subsystems. */
        LLP::OpenListening<StatelessMinerConnection>(servers.stateless_mining.get());

        /* Remove our protocol from suspended state once established. */
        config::fSuspendProtocol.store(false);

        /* Add our connections from commandline. */
        MakeConnections<LLP::TritiumNode>(servers.tritium.get());

        /* Set global system out of suspended state. */
        config::fSuspended.store(false);
    }


    /* Notify the LLP. */
    void Runtime::Release()
    {
        debug::log(0, FUNCTION, "Releasing LLP Triggers");

        /* Release the lookup server and its subsystems. */
        LLP::Release<LookupNode>(servers.lookup.get());

        /* Release the tritium server and its subsystems. */
        LLP::Release<TritiumNode>(servers.tritium.get());

        /* Release the time server and its subsystems. */
        LLP::Release<TimeNode>(servers.time.get());

        /* Release the core API server and its subsystems. */
        LLP::Release<APINode>(servers.api.get());

        /* Release the file server and its subsystems. */
        LLP::Release<FileNode>(servers.file.get());

        /* Release the RPC server and its subsystems. */
        LLP::Release<RPCNode>(servers.rpc.get());

        /* Release the mining server and its subsystems. */
        LLP::Release<Miner>(servers.legacy_mining.get());

        /* Release the stateless miner server and its subsystems. */
        LLP::Release<StatelessMinerConnection>(servers.stateless_mining.get());
    }


    /*  Gracefully disconnect all connected miners before server teardown.
     *
     *  Both stateless (port 9323) and legacy (port 8323) lanes receive the
     *  same NODE_SHUTDOWN (0xD0FF) packet in a single unified sequence:
     *
     *    Phase 1 — Send NODE_SHUTDOWN to every connected miner (both lanes).
     *    Phase 2 — Single shared flush window for TCP send buffers.
     *    Phase 3 — Hard-disconnect every miner and wake DataThreads.
     */
    void Runtime::GracefulDisconnectAllMiners()
    {
        debug::log(0, FUNCTION, "Sending graceful disconnect to all connected miners...");

        uint32_t nStatelessNotifyAttempts = 0;
        uint32_t nLegacyNotifyAttempts    = 0;
        uint32_t nStatelessNotified       = 0;
        uint32_t nLegacyNotified          = 0;
        uint32_t nStatelessDisconnected = 0;
        uint32_t nLegacyDisconnected    = 0;

        /* ── Phase 1: Send NODE_SHUTDOWN to ALL miners (both lanes) ──────── */

        /* Stateless lane (port 9323) */
        if(servers.stateless_mining)
        {
            auto vConns = servers.stateless_mining->GetConnections();
            for(auto& pConn : vConns)
            {
                if(!pConn || !pConn->Connected())
                    continue;

                ++nStatelessNotifyAttempts;

                try
                {
                    pConn->SendNodeShutdown(GracefulShutdown::REASON_GRACEFUL);

                    if(pConn->NodeShutdownSent())
                        ++nStatelessNotified;
                }
                catch(const std::exception& e)
                {
                    debug::error(FUNCTION, "Failed to send NODE_SHUTDOWN to stateless miner ",
                                 pConn->GetAddress().ToStringIP(), ": ", e.what());
                }
                catch(...)
                {
                    debug::error(FUNCTION, "Failed to send NODE_SHUTDOWN to stateless miner ",
                                 pConn->GetAddress().ToStringIP(), ": unknown exception");
                }
            }

            servers.stateless_mining->NotifyEvent();
        }

        /* Legacy lane (port 8323) */
        if(servers.legacy_mining)
        {
            auto vConns = servers.legacy_mining->GetConnections();
            for(auto& pConn : vConns)
            {
                if(!pConn || !pConn->Connected())
                    continue;

                ++nLegacyNotifyAttempts;

                try
                {
                    pConn->SendNodeShutdown(GracefulShutdown::REASON_GRACEFUL);

                    if(pConn->NodeShutdownSent())
                        ++nLegacyNotified;
                }
                catch(const std::exception& e)
                {
                    debug::error(FUNCTION, "Failed to send legacy shutdown notice to miner ",
                                 pConn->GetAddress().ToStringIP(), ": ", e.what());
                }
                catch(...)
                {
                    debug::error(FUNCTION, "Failed to send legacy shutdown notice to miner ",
                                 pConn->GetAddress().ToStringIP(), ": unknown exception");
                }
            }

            servers.legacy_mining->NotifyEvent();
        }

        /* ── Phase 2: Single shared flush window ─────────────────────────── */
        debug::log(0, FUNCTION, "NODE_SHUTDOWN queued for ",
                   nStatelessNotified, "/", nStatelessNotifyAttempts, " stateless and ",
                   nLegacyNotified, "/", nLegacyNotifyAttempts, " legacy miners; waiting ",
                   GracefulShutdown::MINER_SHUTDOWN_FLUSH_MS, " ms for egress before disconnect");
        runtime::sleep(GracefulShutdown::MINER_SHUTDOWN_FLUSH_MS);

        /* ── Phase 3: Hard-disconnect all miners and wake DataThreads ────── */
        if(servers.stateless_mining)
        {
            auto vConns = servers.stateless_mining->GetConnections();
            for(auto& pConn : vConns)
            {
                if(!pConn || !pConn->Connected())
                    continue;

                debug::log(1, FUNCTION, "Disconnecting stateless miner ",
                           pConn->GetAddress().ToStringIP(), " after graceful shutdown wait");

                if(!pConn->NodeShutdownSent())
                    debug::warning(FUNCTION, "Disconnecting stateless miner without prior NODE_SHUTDOWN state: ",
                                   pConn->GetAddress().ToStringIP());

                pConn->Disconnect();
                ++nStatelessDisconnected;
            }

            servers.stateless_mining->NotifyEvent();
        }

        if(servers.legacy_mining)
        {
            auto vConns = servers.legacy_mining->GetConnections();
            for(auto& pConn : vConns)
            {
                if(!pConn || !pConn->Connected())
                    continue;

                debug::log(1, FUNCTION, "Disconnecting legacy miner ",
                           pConn->GetAddress().ToStringIP(), " after graceful shutdown wait");

                if(!pConn->NodeShutdownSent())
                    debug::warning(FUNCTION, "Disconnecting legacy miner without prior NODE_SHUTDOWN state: ",
                                   pConn->GetAddress().ToStringIP());

                pConn->RequestShutdown();
                ++nLegacyDisconnected;
            }

            servers.legacy_mining->NotifyEvent();
        }

        debug::log(0, FUNCTION, "Graceful disconnect complete: ",
                   nStatelessDisconnected, " stateless + ",
                   nLegacyDisconnected, " legacy miners disconnected");

        try
        {
            ColinMiningAgent::Get().on_node_shutdown();
        }
        catch(const std::exception& e)
        {
            debug::error(FUNCTION, "Colin shutdown report failed after miner disconnect: ", e.what());
        }
        catch(...)
        {
            debug::error(FUNCTION, "Colin shutdown report failed after miner disconnect: unknown exception");
        }
    }


    /*  Shutdown the LLP. */
    void Runtime::Shutdown()
    {
        debug::log(0, FUNCTION, "Shutting down LLP");

        /* Gracefully notify and disconnect all miners BEFORE server teardown. */
        try
        {
            GracefulDisconnectAllMiners();
        }
        catch(const std::exception& e)
        {
            debug::error(FUNCTION, "Graceful miner shutdown phase failed: ", e.what());
        }
        catch(...)
        {
            debug::error(FUNCTION, "Graceful miner shutdown phase failed: unknown exception");
        }

        /* Join both report workers while their dependencies still exist. */
        ColinMiningAgent::Get().stop();

        /* Shutdown Falcon Auth. */
        FalconAuth::Shutdown();

        /* Stop the async push-notification worker thread before shutting down
         * the mining servers so any queued notifications are delivered first. */
        MinerPushDispatcher::StopPushWorker();

        /* Stop the prewarmer worker after the push worker so any in-flight
         * warm requests targeting the just-completed tip are drained or
         * dropped before the mining servers go away. */
        MiningTemplatePrewarmer::Instance().Stop();

        /* Destroy the runtime-owned servers in the established shutdown order. */
        servers.Reset();

        /* After all servers shut down, clean up underlying network resources. */
        PeerTLS::Shutdown();
        NetworkShutdown();
    }


    /*  Initialize the LLP. */
    bool Initialize()
    {
        return GetRuntime().Initialize();
    }


    /* Closes the listening sockets on all running servers. */
    void CloseListening()
    {
        GetRuntime().CloseListening();
    }


    /* Restarts the listening sockets on all running servers. */
    void OpenListening()
    {
        GetRuntime().OpenListening();
    }


    /* Notify the LLP. */
    void Release()
    {
        GetRuntime().Release();
    }


    /*  Shutdown the LLP. */
    void Shutdown()
    {
        GetRuntime().Shutdown();
    }
}
