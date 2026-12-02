/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#include <LLP/include/global.h>
#include <LLP/include/port.h>
#include <LLP/types/apinode.h>
#include <LLP/types/rpcnode.h>
#include <LLP/types/miner.h>
#include <LLP/include/lisp.h>
#include <LLP/include/port.h>
#include <LLP/include/channel_state_manager.h>

#include <LLD/include/global.h>

#include <TAO/API/include/global.h>
#include <TAO/API/include/cmd.h>
#include <TAO/API/types/authentication.h>
#include <TAO/Ledger/include/create.h>
#include <TAO/Ledger/include/chainstate.h>
#include <TAO/Ledger/include/dispatch.h>
#include <TAO/Ledger/types/stake_minter.h>
#include <TAO/Ledger/include/timelocks.h>

#include <Util/include/convert.h>
#include <Util/include/filesystem.h>
#include <Util/include/signals.h>
#include <Util/include/daemon.h>

#include <Legacy/include/ambassador.h>
#include <Legacy/include/global.h>
#include <Legacy/wallet/wallet.h>

#ifndef WIN32
#include <sys/resource.h>
#endif


/** RunAutoLogin
 *
 *  Parse credentials and create/unlock SESSION::DEFAULT for unattended mining.
 *  Handles both credential formats:
 *    Compact  : -autologin=username:password[:pin]
 *    Legacy   : -autologin=1 -username=user -password -pin=1234
 *
 *  Must only be called after the node is fully synced and when not in
 *  multiuser mode.  Does not start mining template creation; only creates
 *  and unlocks the default session.
 *
 **/
static void RunAutoLogin()
{
    /* Parse autologin credentials -- two formats are supported:
     *
     *   Compact (single-arg): autologin=username:password[:pin]
     *     The value of -autologin itself carries the credentials.
     *     PIN may be omitted and supplied via the separate -pin arg.
     *
     *   Legacy (multi-arg): autologin=1  username=user  ******  pin=1234
     *     Credentials are read from individual -username/-password/-pin args.
     *
     * Both formats may coexist; the compact format takes precedence for
     * username/password when present.
     */
    std::string strLoginUser = config::GetArg("-username", "");
    std::string strLoginPass = config::GetArg("-password", "");
    std::string strLoginPIN  = config::GetArg("-pin", "");

    /* Detect compact format: value contains ':' (e.g. "alice:s3cr3t" or "alice:s3cr3t:5678")
     * Split on the FIRST colon (username) and SECOND colon (password/pin boundary) only,
     * so passwords that contain colons are preserved intact. */
    {
        const std::string strAutoLoginVal = config::GetArg("-autologin", "");
        const size_t nFirstColon = strAutoLoginVal.find(':');
        if(nFirstColon != std::string::npos)
        {
            std::string strUser = strAutoLoginVal.substr(0, nFirstColon);
            std::string strRest = strAutoLoginVal.substr(nFirstColon + 1);

            /* Find optional second colon that separates password from PIN.
             * Everything between the first and second colon is the password
             * (so passwords may contain colons). */
            const size_t nSecondColon = strRest.find(':');
            std::string strPass = (nSecondColon != std::string::npos)
                                  ? strRest.substr(0, nSecondColon)
                                  : strRest;
            std::string strPIN2 = (nSecondColon != std::string::npos)
                                  ? strRest.substr(nSecondColon + 1)
                                  : "";

            /* Only apply if username and password are both non-empty. */
            if(!strUser.empty() && !strPass.empty())
            {
                strLoginUser = strUser;
                strLoginPass = strPass;
                if(!strPIN2.empty())
                    strLoginPIN = strPIN2;
            }
        }
    }

    /* Create a JSON encoding and call the main API endpoint. */
    encoding::json jParams =
    {
        { "username", strLoginUser },
        { "password", strLoginPass },
        { "pin",      strLoginPIN  }
    };

    /* Handle for -autocreate if specified. */
    std::string strCreate = "create/master";
    if(config::GetBoolArg("-autocreate", false))
    {
        try { TAO::API::Commands::Invoke("profiles", strCreate, jParams); }
        catch(const TAO::API::Exception& e){ debug::notice(FUNCTION, "::autocreate:", e.what()); }
    }

    /* Handle for -autologin if specified. */
    if(config::GetBoolArg("-autologin", false))
    {
        try
        {
            /* Create our local session first. */
            debug::log(0, ANSI_COLOR_BRIGHT_CYAN, "=== AUTOLOGIN: Starting session creation ===", ANSI_COLOR_RESET);
            std::string strLogin = "create/local";
            TAO::API::Commands::Invoke("sessions", strLogin, jParams);
            debug::log(0, ANSI_COLOR_BRIGHT_GREEN, "    Session created successfully", ANSI_COLOR_RESET);

            /* Wait for dynamic indexing services. */
            debug::log(0, "    Waiting for sigchain indexing...");
            std::string strStatus = "status/local";
            uint32_t nWaitCount = 0;
            while(!config::fShutdown.load())
            {
                /* Check our current status against indexing services. */
                const encoding::json jStatus =
                    TAO::API::Commands::Invoke("sessions", strStatus, jParams);

                /* Break once we have indexed sigchain. */
                if(!jStatus["indexing"].get<bool>()) //basic spin-lock
                {
                    debug::log(0, ANSI_COLOR_BRIGHT_GREEN, "    Indexing complete (waited ", nWaitCount, " seconds)", ANSI_COLOR_RESET);
                    break;
                }

                /* Log progress every 5 seconds */
                if(nWaitCount % 5 == 0)
                    debug::log(0, "    Still indexing... (", nWaitCount, " seconds)");

                ++nWaitCount;

                /* Make sure we don't spin at 100% of a CPU core. */
                runtime::sleep(1);
            }

            /* Create a JSON encoding and call the main API endpoint. */
            encoding::json jUnlock =
            {
                { "pin",  strLoginPIN },
                { "notifications",              "1" },
                { "mining",                     "1" },
                { "staking",                    "1" }
            };

            /* Unlock our local session now. */
            debug::log(0, "    Unlocking session for mining/staking/notifications...");
            std::string strUnlock = "unlock/local";
            TAO::API::Commands::Invoke("sessions", strUnlock, jUnlock);
            debug::log(0, ANSI_COLOR_BRIGHT_GREEN, "    Session unlocked successfully", ANSI_COLOR_RESET);

            /* Verify Session::DEFAULT is available */
            if(TAO::API::Authentication::Unlocked(TAO::Ledger::PinUnlock::MINING))
            {
                debug::log(0, ANSI_COLOR_BRIGHT_GREEN, "    Session::DEFAULT verified (mining ready)", ANSI_COLOR_RESET);
            }
            else
            {
                debug::log(0, ANSI_COLOR_BRIGHT_YELLOW, "    Warning: Session::DEFAULT not unlocked for mining", ANSI_COLOR_RESET);
            }

            debug::log(0, ANSI_COLOR_BRIGHT_CYAN, "=== AUTOLOGIN: Complete ===", ANSI_COLOR_RESET);
        }
        catch(const TAO::API::Exception& e){ debug::notice(FUNCTION, "::autologin: ", e.what()); }
    }
}


/** Startup
 *
 *  Wrap all our initialization logic here that needs to run in the background after startup.
 *
 **/
void Startup()
{
    /* Add our connections from commandline. */
    LLP::MakeConnections<LLP::TimeNode>   (LLP::TIME_SERVER);
    LLP::MakeConnections<LLP::TritiumNode>(LLP::TRITIUM_SERVER);

    /* Run our autologin scripts now. */
    if(config::GetBoolArg("-autocreate", false) || config::GetBoolArg("-autologin", false))
    {
        /* Check that we are in single-user mode. */
        if(config::fMultiuser.load())
        {
            /* Output our new warning message if the API was disabled. */
            debug::log(0, ANSI_COLOR_BRIGHT_RED, "-autocreate and -autologin DISABLED", ANSI_COLOR_RESET);
            debug::log(0, ANSI_COLOR_BRIGHT_YELLOW, "You cannot use -multiuser=1 with -auto(type) arguments.", ANSI_COLOR_RESET);

            return;
        }

        /* Defer autologin until the node is fully synchronized.
         *
         * Unattended mining nodes often restart after downtime and begin a
         * resync before they are ready to sign block templates.  Creating
         * SESSION::DEFAULT while the chain is still catching up wastes index
         * work and may produce stale templates.  We wait here -- checking
         * every few seconds -- and only run autologin once sync completes.
         *
         * If the node is already synced at startup (common for nodes that
         * were only briefly offline) the check is false immediately and we
         * fall through without any sleep.
         */
        if(TAO::Ledger::ChainState::Synchronizing())
        {
            debug::log(0, "AUTOLOGIN: waiting for sync to complete before creating SESSION::DEFAULT");

            /* Poll at this interval (ms); respect shutdown signal. */
            static const uint32_t AUTOLOGIN_SYNC_POLL_INTERVAL_MS = 3000;
            while(!config::fShutdown.load() && TAO::Ledger::ChainState::Synchronizing())
                runtime::sleep(AUTOLOGIN_SYNC_POLL_INTERVAL_MS);

            /* If we woke up due to shutdown, bail out cleanly. */
            if(config::fShutdown.load())
                return;

            debug::log(0, "AUTOLOGIN: sync complete, creating SESSION::DEFAULT");
        }

        /* Run the autologin flow exactly once. */
        RunAutoLogin();
    }
}

int main(int argc, char** argv)
{
    /* Setup the timer timer. */
    runtime::timer timer;
    timer.Start();


    /* Handle all the signals with signal handler method. */
    SetupSignals();


    /* Read the configuration file. Pass argc and argv for possible -datadir setting */
    config::ReadConfigFile(config::mapArgs, config::mapMultiArgs, argc, argv);


    /* Parse out the parameters */
    config::ParseParameters(argc, argv);


    /* Once we have read in the CLI paramters and config file, cache the args into global variables*/
    config::CacheArgs();


    /* Initalize the debug logger. */
    debug::Initialize();


    /* Handle Commandline switch */
    for(int i = 1; i < argc; ++i)
    {
        /* Handle for commandline API/RPC */
        if(!convert::IsSwitchChar(argv[i][0]))
        {
            StartSignalMonitor();
            /* As a helpful shortcut, if the method name includes a "/" then we will assume it is meant for the API. */
            const std::string strEndpoint = std::string(argv[i]);

            /* Handle for API if symbol detected. */
            if(strEndpoint.find('/') != strEndpoint.npos || config::GetBoolArg(std::string("-api")))
                return TAO::API::CommandLineAPI(argc, argv, i);

            return TAO::API::CommandLineRPC(argc, argv, i);
        }
    }


    /* Handle forensic fork analysis commands */
    if(config::GetBoolArg("-forensicforks", false) || config::GetBoolArg("-analyzeforks", false))
    {
        StartSignalMonitor();
        /* Initialize minimal subsystems for forensic analysis */
        debug::log(0, FUNCTION, "Starting forensic fork analysis...");
        
        /* Initialize LLD to access blockchain data */
        LLD::Initialize();
        
        /* Initialize ChainState to access block data */
        TAO::Ledger::ChainState::Initialize();
        
        /* Run comprehensive forensic analysis */
        LLP::ForensicForkInfo info = LLP::ChannelStateManager::AnalyzeChannelHeightDiscrepancy();
        
        /* Shutdown and exit */
        LLD::Shutdown();
        debug::Shutdown();
        
        return 0;
    }
    
    /* Handle channel statistics output */
    if(config::GetBoolArg("-channelstats", false))
    {
        StartSignalMonitor();
        /* Initialize minimal subsystems for stats */
        debug::log(0, FUNCTION, "Retrieving channel height statistics...");
        
        /* Initialize LLD to access blockchain data */
        LLD::Initialize();
        
        /* Initialize ChainState to access block data */
        TAO::Ledger::ChainState::Initialize();
        
        /* Get and output statistics */
        std::string strStats = LLP::ChannelStateManager::GetChannelHeightStatistics();
        debug::log(0, "\n", strStats);
        
        /* Shutdown and exit */
        LLD::Shutdown();
        debug::Shutdown();
        
        return 0;
    }


    /* Log the startup information now. */
    debug::LogStartup(argc, argv);


    /* Run the process as Daemon RPC/LLP Server if Flagged. */
    if(config::fDaemon)
    {
        debug::log(0, FUNCTION, "-daemon flag enabled. Running in background");
        Daemonize();
    }

    StartSignalMonitor();


    /* Create directories if they don't exist yet. */
    if(!filesystem::exists(config::GetDataDir()) &&
        filesystem::create_directory(config::GetDataDir()))
    {
        debug::log(0, FUNCTION, "Generated Path ", config::GetDataDir());
    }


    /* Check for failures or shutdown. */
    bool fFailed = config::fShutdown.load();
    bool fDispatchInitialized = false;
    bool fLegacyInitialized = false;
    bool fLLPFailed = false;
    if(!fFailed)
    {
        /* Initialize LLD. */
        LLD::Initialize();


        /* Initialize dispatch relays. */
        TAO::Ledger::Dispatch::Initialize();
        fDispatchInitialized = true;


        /* Initialize ChainState. */
        TAO::Ledger::ChainState::Initialize();


        /* Run our LLD indexing operations. */
        LLD::Indexing();


        /* Initialize Legacy Environment. */
        fLegacyInitialized = Legacy::Initialize();
        if(!fLegacyInitialized)
        {
            config::fShutdown.store(true);
            fFailed = true;
        }


        /* Initialize the Lower Level Protocol. */
        if(!fFailed && (!LLP::Initialize() || config::fShutdown.load()))
        {
            config::fShutdown.store(true);
            fLLPFailed = true;
            fFailed = true;
        }
    }

    if(!fFailed)
    {
        /* Startup performance metric. */
        debug::log(0, FUNCTION, "Started up in ", timer.ElapsedMilliseconds(), "ms");


        /* Set the initialized flags. */
        config::fInitialized.store(true);


        /* Kick off our startup thread for post-startup processing. */
        std::thread tStartup = std::thread(Startup);


        /* Initialize generator thread. */
        std::thread thread;
        if(config::fHybrid.load())
            thread = std::thread(TAO::Ledger::ThreadGenerator);


        /* Wait for shutdown. */
        if(!config::GetBoolArg(std::string("-gdb")))
        {
            std::mutex SHUTDOWN_MUTEX;
            std::unique_lock<std::mutex> SHUTDOWN_LOCK(SHUTDOWN_MUTEX);
            SHUTDOWN.wait(SHUTDOWN_LOCK, []{ return config::fShutdown.load(); });
        }


        /* GDB mode waits for keyboard input to initiate clean shutdown. */
        else
        {
            getchar();
            config::fShutdown = true;
        }


        /* Wait for our startup thread to finish. */
        tStartup.join();


        /* Stop stake minter if running. Minter ignores request if not running, so safe to just call both */
        TAO::Ledger::StakeMinter::GetInstance().Stop();


        /* Wait for the private condition. */
        if(config::fHybrid.load())
        {
            TAO::Ledger::PRIVATE_CONDITION.notify_all();
            thread.join();
        }
    }

    if(fDispatchInitialized)
        TAO::Ledger::Dispatch::Shutdown();

    /* Shutdown metrics. */
    timer.Reset();


    /* Release network triggers. */
    LLP::Release();


    /* Shutdown the API subsystems. */
    TAO::API::Shutdown();


    /* Shutdown network subsystem. */
    LLP::Shutdown();


    /* Shutdown LLL sub-systems. */
    LLD::Shutdown();


    if(fLegacyInitialized)
        Legacy::Shutdown();


    /* Startup performance metric. */
    debug::log(0, FUNCTION, "Closed in ", timer.ElapsedMilliseconds(), "ms");


    /* Close the debug log file once and for all. */
    debug::Shutdown();


    return fLLPFailed ? EXIT_FAILURE : EXIT_SUCCESS;
}
