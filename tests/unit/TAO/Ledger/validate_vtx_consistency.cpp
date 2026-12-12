/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#include <LLC/include/random.h>
#include <LLD/include/global.h>
#include <TAO/Ledger/include/stateless_block_utility.h>
#include <TAO/Ledger/types/genesis.h>
#include <TAO/Ledger/types/mempool.h>
#include <TAO/Ledger/types/transaction.h>
#include <TAO/Ledger/types/tritium.h>
#include <unit/catch2/catch.hpp>

#include <vector>

namespace
{
    TAO::Ledger::Transaction MakeTx(const uint256_t& hashGenesis, const uint32_t nSeq,
                                    const uint512_t hashPrevTx = 0, const uint32_t nTimeOffset = 0)
    {
        TAO::Ledger::Transaction tx;
        tx.hashGenesis = hashGenesis;
        tx.nSequence   = nSeq;
        tx.hashPrevTx  = hashPrevTx;
        tx.nTimestamp  = 1700000000u + nSeq + nTimeOffset;
        tx.nKeyType    = TAO::Ledger::SIGNATURE::BRAINPOOL;
        tx.nNextType   = TAO::Ledger::SIGNATURE::BRAINPOOL;
        return tx;
    }

    struct ConsistencyFixture
    {
        std::vector<uint256_t> anchors;
        std::vector<uint512_t> diskTransactions;
        std::vector<uint512_t> poolTransactions;
        TAO::Ledger::TritiumBlock block;

        ConsistencyFixture()
        {
            block.nChannel = 1;
        }

        ~ConsistencyFixture()
        {
            for(const auto& hash : poolTransactions)
                TAO::Ledger::mempool.Remove(hash);
            for(const auto& hash : diskTransactions)
                LLD::Ledger->EraseTx(hash);
            for(const auto& genesis : anchors)
                LLD::Ledger->EraseLast(genesis);
        }

        void SetAnchor(const TAO::Ledger::Transaction& tx)
        {
            const uint512_t hash = tx.GetHash();
            diskTransactions.push_back(hash);
            REQUIRE(LLD::Ledger->WriteTx(hash, tx));
            anchors.push_back(tx.hashGenesis);
            REQUIRE(LLD::Ledger->WriteLast(tx.hashGenesis, hash));
        }

        uint512_t AddToPool(const TAO::Ledger::Transaction& tx, bool fInBlock = true)
        {
            const uint512_t hash = tx.GetHash();
            REQUIRE(TAO::Ledger::mempool.AddUnchecked(tx));
            poolTransactions.push_back(hash);
            if(fInBlock)
                block.vtx.emplace_back(TAO::Ledger::TRANSACTION::TRITIUM, hash);
            return hash;
        }

        void AddToDisk(const uint512_t& hash, const TAO::Ledger::Transaction& tx)
        {
            diskTransactions.push_back(hash);
            REQUIRE(LLD::Ledger->WriteTx(hash, tx));
            block.vtx.emplace_back(TAO::Ledger::TRANSACTION::TRITIUM, hash);
        }
    };
}

TEST_CASE("ValidateVtxSigchainConsistency uses disk and in-block anchors",
    "[validate_vtx_consistency][ledger]")
{
    ConsistencyFixture fixture;
    const uint256_t genesis = TAO::Ledger::Genesis(LLC::GetRand256(), true);
    const auto tx0 = MakeTx(genesis, 0);
    const auto tx1 = MakeTx(genesis, 1, tx0.GetHash());
    const auto tx2 = MakeTx(genesis, 2, tx1.GetHash());

    SECTION("mempool-only predecessor not in the block is rejected")
    {
        fixture.SetAnchor(tx0);
        fixture.AddToPool(tx1, false);
        fixture.AddToDisk(tx2.GetHash(), tx2);
        uint512_t hashPoolLast = 0;
        REQUIRE(LLD::Ledger->ReadLast(genesis, hashPoolLast, TAO::Ledger::FLAGS::MEMPOOL));
        REQUIRE(hashPoolLast == tx1.GetHash());
        REQUIRE_FALSE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));
    }

    SECTION("disk-confirmed predecessor is accepted")
    {
        fixture.SetAnchor(tx0);
        fixture.AddToPool(tx1);
        REQUIRE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));
    }

    SECTION("stale predecessor versus disk anchor is rejected")
    {
        fixture.SetAnchor(tx1);
        fixture.AddToPool(MakeTx(genesis, 2, tx0.GetHash()));
        REQUIRE_FALSE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));
    }

    SECTION("in-block predecessor takes priority over disk")
    {
        fixture.SetAnchor(tx0);
        fixture.AddToPool(tx1);
        fixture.AddToPool(tx2);
        REQUIRE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));
    }

    SECTION("stale second in-block transaction is rejected")
    {
        fixture.SetAnchor(tx0);
        fixture.AddToPool(tx1);
        fixture.AddToPool(MakeTx(genesis, 2, tx0.GetHash()));
        REQUIRE_FALSE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));
    }

    SECTION("first transaction sets the in-block anchor")
    {
        fixture.SetAnchor(tx2);
        fixture.AddToPool(tx0);
        fixture.AddToPool(tx1);
        REQUIRE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));
    }

    SECTION("missing disk anchor defers to Connect")
    {
        fixture.AddToPool(tx1);
        fixture.AddToPool(tx2);
        REQUIRE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));
    }

    SECTION("a deferred transaction still anchors the next in-block transaction")
    {
        fixture.AddToPool(tx1);
        fixture.AddToPool(MakeTx(genesis, 2, tx0.GetHash()));
        REQUIRE_FALSE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));
    }

    SECTION("hash channel also rejects a stale predecessor")
    {
        fixture.block.nChannel = 2;
        fixture.SetAnchor(tx1);
        fixture.AddToPool(MakeTx(genesis, 2, tx0.GetHash()));
        REQUIRE_FALSE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));
    }
}

TEST_CASE("ValidateVtxSigchainConsistency rejects malformed self-reference",
    "[validate_vtx_consistency][ledger]")
{
    ConsistencyFixture fixture;
    const uint256_t genesis = TAO::Ledger::Genesis(LLC::GetRand256(), true);
    const uint512_t hash = LLC::GetRand512();
    const auto tx = MakeTx(genesis, 1, hash);

    /* A synthetic DB key is needed because a real self-hashing tx is infeasible. */
    fixture.AddToDisk(hash, tx);
    REQUIRE_FALSE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));
}

TEST_CASE("ValidateVtxSigchainConsistency keeps cross-genesis anchors independent",
    "[validate_vtx_consistency][ledger]")
{
    ConsistencyFixture fixture;
    const uint256_t genesisA = TAO::Ledger::Genesis(LLC::GetRand256(), true);
    const uint256_t genesisB = TAO::Ledger::Genesis(LLC::GetRand256(), true);
    const auto txA0 = MakeTx(genesisA, 0);
    const auto txA1 = MakeTx(genesisA, 1, txA0.GetHash());
    const auto txB0 = MakeTx(genesisB, 0);
    const auto txB0Alt = MakeTx(genesisB, 0, 0, 999);

    fixture.SetAnchor(txA0);
    fixture.SetAnchor(txB0);
    fixture.AddToPool(txA1);
    REQUIRE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));

    fixture.AddToPool(MakeTx(genesisB, 1, txB0Alt.GetHash()));
    REQUIRE_FALSE(TAO::Ledger::ValidateVtxSigchainConsistency(fixture.block));
}
