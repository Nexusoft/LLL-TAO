/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#include <Legacy/include/money.h>
#include <Legacy/wallet/wallet.h>

#include <LLP/types/apinode.h>
#include <LLP/include/network.h>
#include <LLP/include/global.h>
#include <LLP/include/version.h>
#include <LLP/include/lisp.h>
#include <LLP/include/manager.h>
#include <LLP/include/trust_address.h>

#include <TAO/API/types/commands/system.h>
#include <TAO/API/types/commands/ledger.h>
#include <TAO/Ledger/include/chainstate.h>
#include <TAO/Ledger/include/mining_readiness.h>
#include <TAO/Ledger/include/process.h>
#include <TAO/Ledger/types/mempool.h>

#include <Util/include/debug.h>
#include <Util/include/runtime.h>
#include <Util/include/json.h>
#include <Util/include/config.h>
#include <Util/include/version.h>
#include <Util/include/signals.h>


/* Global TAO namespace. */
namespace TAO
{

    /* API Layer namespace. */
    namespace API
    {

        /* Standard initialization function. */
        void System::Initialize()
        {
            /* Handle for get/info. */
            mapFunctions["get/info"] = Function
            (
                std::bind
                (
                    &System::GetInfo,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
                , ENABLE::FILTERS
            );


            /* Handle for get/metrics. */
            mapFunctions["get/metrics"] = Function
            (
                std::bind
                (
                    &System::Metrics,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                ),
                {
                    ENABLE::CACHING | ENABLE::FILTERS,
                    &nBlockCounter
                }
            );


            /* Handle for get/info. */
            mapFunctions["stop"] = Function
            (
                std::bind
                (
                    &System::Stop,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );


            /* Handle for stop. */
            mapFunctions["stop"] = Function
            (
                std::bind
                (
                    &System::Stop,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );


            /* Handle for list/peers. */
            mapFunctions["list/peers"] = Function
            (
                std::bind
                (
                    &System::ListPeers,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
                , ENABLE::FILTERS | ENABLE::QUERIES | ENABLE::OPERATORS | ENABLE::SORTING
            );


            /* Handle for list/lisp-eids. */
            mapFunctions["list/lisp-eids"] = Function
            (
                std::bind
                (
                    &System::LispEIDs,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );

            /* Handle for validate/address */
            mapFunctions["validate/address"] = Function
            (
                std::bind
                (
                    &System::Validate,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );


            /* Handle for get/mininginfo */
            mapFunctions["get/mininginfo"] = Function
            (
                std::bind
                (
                    &System::GetMiningInfo,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );


            /* Handle for set/mining */
            mapFunctions["set/mining"] = Function
            (
                std::bind
                (
                    &System::SetMining,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );


            /* Handle for list/miners */
            mapFunctions["list/miners"] = Function
            (
                std::bind
                (
                    &System::ListMiners,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );


            /* Handle for get/minerstatus */
            mapFunctions["get/minerstatus"] = Function
            (
                std::bind
                (
                    &System::GetMinerStatus,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );


            /* Handle for disconnect/miner */
            mapFunctions["disconnect/miner"] = Function
            (
                std::bind
                (
                    &System::DisconnectMiner,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );


            /* Handle for generate/falconkey */
            mapFunctions["generate/falconkey"] = Function
            (
                std::bind
                (
                    &System::GenerateFalconKey,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );


            /* Handle for list/falconkeys */
            mapFunctions["list/falconkeys"] = Function
            (
                std::bind
                (
                    &System::ListFalconKeys,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );


            /* Handle for test/falconauth */
            mapFunctions["test/falconauth"] = Function
            (
                std::bind
                (
                    &System::TestFalconAuth,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );


            /* Handle for bind/falconkey */
            mapFunctions["bind/falconkey"] = Function
            (
                std::bind
                (
                    &System::BindFalconKey,
                    this,
                    std::placeholders::_1,
                    std::placeholders::_2
                )
            );

        }


        /* stop"
        *  Stop Nexus server */
        encoding::json System::Stop(const encoding::json& params, const bool fHelp)
        {
            /* Check for password argument. */
            const std::string strPassword = config::GetArg("-system/stop", "");
            if(!strPassword.empty())
            {
                /* Check that we have a password. */
                if(params.find("password") == params.end())
                    throw Exception(-128, "Missing password");

                /* Check our shutdown credentials. */
                if(params["password"] != strPassword)
                    throw Exception(-139, "Invalid credentials");
            }

            // Shutdown will take long enough that the response should get back
            Shutdown();
            return std::string("Nexus server stopping");
        }


        /* Reurns a summary of node and ledger information for the currently running node. */
        encoding::json System::GetInfo(const encoding::json& params, const bool fHelp)
        {
            /* Declare return JSON object */
            encoding::json jRet;

            /* The daemon version*/
            jRet["version"] = version::CLIENT_VERSION_BUILD_STRING;

            /* The LLP version*/
            jRet["protocolversion"] = LLP::PROTOCOL_VERSION;

            /* Legacy wallet version*/
            #ifndef NO_WALLET
            if(!config::fClient.load())
                jRet["walletversion"] = Legacy::Wallet::Instance().GetVersion();
            #endif

            /* Current unified time as reported by this node*/
            jRet["timestamp"] = runtime::unifiedtimestamp();

            /* The hostname of this machine */
            jRet["hostname"]  = LLP::strHostname;

            /* The current data directory. */
            jRet["directory"] = config::GetDataDir();

            /* The IP address, if known */
            if(LLP::TritiumNode::addrThis.load().IsValid())
                jRet["address"] = LLP::TritiumNode::addrThis.load().ToStringIP();

            /* If this node is running on the testnet then this shows the testnet number*/
            if(config::fTestNet.load())
                jRet["testnet"] = config::GetArg("-testnet", 0); //we don't need to show this value if in production mode

            /* Whether this node is running in hybrid or private mode */
            jRet["private"] = (config::fHybrid.load() && config::fTestNet.load());
            jRet["hybrid"]  = (config::fHybrid.load() && !config::fTestNet.load());

            /* Add our latency parameter if private or hybrid. */
            if(config::fHybrid.load())
            {
                /* Extract our latency parameter. */
                const uint64_t nLatency =
                    config::GetArg("-latency", 5000); //default value of 5 seconds

                jRet["latency"] = nLatency;
            }

            /* Whether this node is running in multiuser mode */
            jRet["multiuser"] = config::fMultiuser.load();

            /* Number of logged in sessions */
            //if(config::fMultiuser.load())
            //    jRet["sessions"] = TAO::API::GetSessionManager().Size();

            /* Whether this node is running in client mode */
            jRet["litemode"] = config::fClient.load();

            /* Whether this node is running the legacy wallet */
            #ifdef NO_WALLET
            jRet["nolegacy"] = true;
            #endif

            /* The current block height of this node */
            jRet["blocks"]          = TAO::Ledger::ChainState::nBestHeight.load();

            /* Flag indicating whether this node is currently syncrhonizing */
            jRet["synchronized"]    = !TAO::Ledger::ChainState::Synchronizing();
            jRet["syncing"]         = false; // default sync value
            const auto mining = TAO::Ledger::ChainState::MiningReadinessSnapshot();
            jRet["mining_readiness"] = {
                {"ready", mining.ready}, {"reason", mining.reason},
                {"epoch", mining.epoch}, {"fresh_peers", mining.peers},
                {"required_peers", mining.required}, {"local_bypass", mining.bypass},
                {"ignored_unresolved_peers", mining.ignored}
            };

            /* Populate our sync related data. */
            if(TAO::Ledger::nSyncSession.load() != 0)
                jRet["syncing"] = TAO::API::Ledger::SyncStatus(params, false);

            /* Number of transactions in the node's mempool*/
            jRet["txtotal"] = TAO::Ledger::mempool.Size();
            jRet["conflicts"] = TAO::Ledger::mempool.Conflicts();
            jRet["conflict_deps"] = TAO::Ledger::mempool.ConflictDependents();

            /* Then check connections to the tritium server */
            if(LLP::TRITIUM_SERVER)
            {
                jRet["connections"] = LLP::TRITIUM_SERVER->GetConnectionCount();
                const auto recovery = LLP::TRITIUM_SERVER->GetPeerRecoveryStatus();
                jRet["peer_recovery"] = {
                    {"enabled", recovery.enabled},
                    {"suspended", recovery.suspended},
                    {"resolving", recovery.resolving},
                    {"state", recovery.state},
                    {"last_succeeded", recovery.lastSucceeded},
                    {"incoming", recovery.incoming},
                    {"outgoing", recovery.outgoing},
                    {"eligible", recovery.eligible},
                    {"last_attempt", recovery.lastAttempt},
                    {"last_success", recovery.lastSuccess},
                    {"retry_in", recovery.retryIn}
                };
            }

            return jRet;
        }


        /* Returns information about the peers currently connected to this node */
        encoding::json System::ListPeers(const encoding::json& params, const bool fHelp)
        {
            /* Declare the JSON response object*/
            encoding::json jRet = encoding::json::array();

            /* Get the connections from the tritium server */
            std::vector<std::shared_ptr<LLP::TritiumNode>> vConnections = LLP::TRITIUM_SERVER->GetConnections();

            /* Iterate the connections*/
            for(const auto& connection : vConnections)
            {
                /* Skip over inactive connections. */
                if(!connection.get())
                    continue;

                /* Push the active connection. */
                if(connection.get()->Connected())
                {
                    encoding::json obj;

                    /* The IPV4/V6 address */
                    obj["address"]  = connection.get()->addr.ToString();

                    /* The version string of the connected peer */
                    obj["type"]     = connection.get()->strFullVersion;

                    /* The protocol version being used to communicate */
                    obj["version"]  = connection.get()->nProtocolVersion;

                    /* Session ID for the current connection */
                    obj["session"]  = connection.get()->nCurrentSession;

                    /* Flag indicating whether this was an outgoing connection or incoming */
                    obj["outgoing"] = connection.get()->fOUTGOING.load();
                    obj["tls"]      = connection.get()->IsSSL();

                    /* The current height of the peer */
                    obj["height"]   = connection.get()->nCurrentHeight;

                    /* block hash of the peer's best chain */
                    obj["best"]     = connection.get()->hashBestChain.SubString();

                    /* block hash of the peer's best chain */
                    if(connection.get()->hashGenesis != 0)
                        obj["genesis"] = connection.get()->hashGenesis.SubString();

                    /* The calculated network latency between this node and the peer */
                    obj["latency"]  = connection.get()->nLatency.load();

                    /* Unix timestamp of the last time this node had any communications with the peer */
                    obj["lastseen"] = connection.get()->nLastPing.load();

                    /* See if the connection is in the address manager. Use the atomic
                     * Get() overload so a concurrent removal/ban between a separate
                     * Has()/Get() pair can't throw std::out_of_range. */
                    LLP::TrustAddress addrInfo;
                    if(LLP::TRITIUM_SERVER->GetAddressManager() != nullptr
                    && LLP::TRITIUM_SERVER->GetAddressManager()->Get(connection.get()->addr, addrInfo))
                    {
                        /* The number of connections successfully established with this peer since this node started */
                        obj["connects"] = addrInfo.nConnected;

                        /* The number of connections dropped with this peer since this node started */
                        obj["drops"]    = addrInfo.nDropped;

                        /* The number of failed connection attempts to this peer since this node started */
                        obj["fails"]    = addrInfo.nFailed;

                        /* The score value assigned to this peer based on latency and other connection statistics.   */
                        obj["score"]    = addrInfo.Score();
                    }

                    jRet.push_back(obj);
                }
            }


            return jRet;
        }

    }

}
