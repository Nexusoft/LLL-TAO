/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#include <LLD/keychain/hashmap.h>
#include <LLD/include/enum.h>
#include <LLD/include/storage_files.h>
#include <LLD/include/version.h>
#include <LLD/hash/xxh3.h>

#include <Util/templates/datastream.h>
#include <Util/include/filesystem.h>
#include <Util/include/debug.h>
#include <Util/include/hex.h>

#include <algorithm>
#include <array>
#include <memory>

namespace LLD
{

    static bool IsZeroFilled(const std::string& path)
    {
        std::ifstream stream(path, std::ios::binary);
        std::array<char, 64 * 1024> bytes;
        do
        {
            stream.read(bytes.data(), bytes.size());
            if(std::any_of(bytes.begin(), bytes.begin() + stream.gcount(), [](char byte) { return byte != 0; }))
                return false;
        } while(stream);

        return stream.eof() && !stream.bad();
    }

    /* The Database Constructor. To determine file location and the Bytes per Record. */
    BinaryHashMap::BinaryHashMap(const std::string& strBaseLocationIn, const uint8_t nFlagsIn,
                                 const uint64_t nBucketsIn, bool fAllowEmpty,
                                 const std::vector<uint64_t>* pvSectorSizes)
    : KEY_MUTEX              ( )
    , strBaseLocation        (strBaseLocationIn)
    , fileCache              (new TemplateLRU<uint16_t, std::fstream*>(8))
    , pindex                 (nullptr)
    , hashmap                (nBucketsIn)
    , HASHMAP_TOTAL_BUCKETS  (nBucketsIn)
    , HASHMAP_MAX_KEY_SIZE   (32)
    , HASHMAP_KEY_ALLOCATION (static_cast<uint16_t>(HASHMAP_MAX_KEY_SIZE + 13))
    , nFlags                 (nFlagsIn)
    , RECORD_MUTEX           (1024)
    {
        Initialize(fAllowEmpty, pvSectorSizes);
    }


    /* Copy Constructor */
    BinaryHashMap::BinaryHashMap(const BinaryHashMap& map)
    : KEY_MUTEX              ( )
    , strBaseLocation        (map.strBaseLocation)
    , fileCache              (map.fileCache)
    , pindex                 (map.pindex)
    , hashmap                (map.hashmap)
    , HASHMAP_TOTAL_BUCKETS  (map.HASHMAP_TOTAL_BUCKETS)
    , HASHMAP_MAX_KEY_SIZE   (map.HASHMAP_MAX_KEY_SIZE)
    , HASHMAP_KEY_ALLOCATION (map.HASHMAP_KEY_ALLOCATION)
    , nFlags                 (map.nFlags)
    , RECORD_MUTEX           (map.RECORD_MUTEX.size())
    {
        Initialize();
    }


    /* Move Constructor */
    BinaryHashMap::BinaryHashMap(BinaryHashMap&& map)
    : KEY_MUTEX              ( )
    , strBaseLocation        (std::move(map.strBaseLocation))
    , fileCache              (std::move(map.fileCache))
    , pindex                 (std::move(map.pindex))
    , hashmap                (std::move(map.hashmap))
    , HASHMAP_TOTAL_BUCKETS  (std::move(map.HASHMAP_TOTAL_BUCKETS))
    , HASHMAP_MAX_KEY_SIZE   (std::move(map.HASHMAP_MAX_KEY_SIZE))
    , HASHMAP_KEY_ALLOCATION (std::move(map.HASHMAP_KEY_ALLOCATION))
    , nFlags                 (std::move(map.nFlags))
    , RECORD_MUTEX           (map.RECORD_MUTEX.size())
    {
        Initialize();
    }


    /* Copy Assignment Operator */
    BinaryHashMap& BinaryHashMap::operator=(const BinaryHashMap& map)
    {
        strBaseLocation        = map.strBaseLocation;
        fileCache              = map.fileCache;
        pindex                 = map.pindex;
        hashmap                = map.hashmap;
        HASHMAP_TOTAL_BUCKETS  = map.HASHMAP_TOTAL_BUCKETS;
        HASHMAP_MAX_KEY_SIZE   = map.HASHMAP_MAX_KEY_SIZE;
        HASHMAP_KEY_ALLOCATION = map.HASHMAP_KEY_ALLOCATION;
        nFlags                 = map.nFlags;

        Initialize();

        return *this;
    }


    /* Move Assignment Operator */
    BinaryHashMap& BinaryHashMap::operator=(BinaryHashMap&& map)
    {
        strBaseLocation        = std::move(map.strBaseLocation);
        fileCache              = std::move(map.fileCache);
        pindex                 = std::move(map.pindex);
        hashmap                = std::move(map.hashmap);
        HASHMAP_TOTAL_BUCKETS  = std::move(map.HASHMAP_TOTAL_BUCKETS);
        HASHMAP_MAX_KEY_SIZE   = std::move(map.HASHMAP_MAX_KEY_SIZE);
        HASHMAP_KEY_ALLOCATION = std::move(map.HASHMAP_KEY_ALLOCATION);
        nFlags                 = std::move(map.nFlags);

        Initialize();

        return *this;
    }


    /* Default Destructor */
    BinaryHashMap::~BinaryHashMap()
    {
        if(fileCache)
            delete fileCache;

        if(pindex)
            delete pindex;
    }


    /*  Compresses a given key until it matches size criteria. */
    void BinaryHashMap::CompressKey(std::vector<uint8_t>& vData, uint16_t nSize)
    {
        /* Loop until key is of desired size. */
        while(vData.size() > nSize)
        {
            /* Loop half of the key to XOR elements. */
            uint64_t nSize2 = (vData.size() >> 1);
            for(uint64_t i = 0; i < nSize2; ++i)
            {
                uint64_t i2 = (i << 1);
                if(i2 < (nSize2 << 1))
                    vData[i] = vData[i] ^ vData[i2];
            }

            /* Resize the container to half its size. */
            vData.resize(std::max(uint16_t(nSize2), nSize));
        }
    }


    /* Calculates a bucket to be used for the hashmap allocation. */
    uint32_t BinaryHashMap::GetBucket(const std::vector<uint8_t>& vKey)
    {
        /* Get an xxHash. */
        uint64_t nBucket = XXH64(&vKey[0], vKey.size(), 0) / 7;

        return static_cast<uint32_t>(nBucket % HASHMAP_TOTAL_BUCKETS);
    }


    bool BinaryHashMap::MayHaveRecords() const
    {
        LOCK(KEY_MUTEX);
        return indexState != IndexState::Complete
            || std::any_of(hashmap.begin(), hashmap.end(), [](uint16_t nEntries) { return nEntries != 0; });
    }


    bool BinaryHashMap::ValidateSectorRanges(const std::string& strShard, uint32_t nShard, uint32_t nBuckets,
                                             const std::vector<uint64_t>& vSectorSizes) const
    {
        std::ifstream stream(strShard, std::ios::binary);
        if(!stream)
            return debug::error(FUNCTION, "could not open hashmap shard ", strShard);

        constexpr uint32_t BUCKETS_PER_BATCH = 4096;
        DataStream ssKeys(SER_LLD, DATABASE_VERSION);
        ssKeys.reserve(BUCKETS_PER_BATCH * HASHMAP_KEY_ALLOCATION);
        SectorKey key;

        /* Read batches rather than seeking once for every key. Skip runs
         * without indexed slots, which are common in deeper shards. */
        for(uint32_t nBucket = 0; nBucket < nBuckets;)
        {
            const uint32_t nFirst = nBucket;
            while(nBucket < nBuckets && hashmap[nBucket] <= nShard)
                ++nBucket;
            if(nBucket == nBuckets)
                break;
            if(nBucket != nFirst)
                stream.seekg(uint64_t(nBucket) * HASHMAP_KEY_ALLOCATION, std::ios::beg);

            const uint32_t nCount = std::min(BUCKETS_PER_BATCH, nBuckets - nBucket);
            ssKeys.resize(nCount * HASHMAP_KEY_ALLOCATION);
            if(!stream.read(reinterpret_cast<char*>(ssKeys.data()), ssKeys.size()))
                return debug::error(FUNCTION, "could not read hashmap shard ", strShard, " at bucket ", nBucket);

            for(uint32_t i = 0; i < nCount; ++i)
            {
                if(hashmap[nBucket + i] <= nShard)
                    continue;

                ssKeys.SetPos(i * HASHMAP_KEY_ALLOCATION);
                ssKeys >> key;
                if(!key.Ready() || key.nSectorSize == 0) // Erased slots and key-only entries carry no data.
                    continue;

                const uint64_t nEnd = uint64_t(key.nSectorStart) + key.nSectorSize;
                if(key.nSectorFile >= vSectorSizes.size() || nEnd > vSectorSizes[key.nSectorFile])
                    return debug::error(FUNCTION, "hashmap shard ", strShard, " bucket ", nBucket + i,
                        " references data outside sector ", key.nSectorFile, " (offset ", key.nSectorStart,
                        ", length ", key.nSectorSize, ")");
            }
            nBucket += nCount;
        }

        return true;
    }


    /*  Read a key index from the disk hashmaps. */
    void BinaryHashMap::Initialize(bool fAllowEmpty, const std::vector<uint64_t>* pvSectorSizes)
    {
        indexState = IndexState::Unusable;
        bool fShortIndex = false;

        /* Build the hashmap indexes. */
        const std::string index = strBaseLocation + KEYCHAIN_FILE_PREFIX + "index";
        const bool fExistingIndex = filesystem::exists(index);
        uint64_t nTotalKeys = 0;
        std::vector<uint64_t> vRequiredShardSizes;
        if(!fExistingIndex)
        {
            if(!fAllowEmpty)
            {
                debug::error(FUNCTION, "missing hashmap index with existing or unreadable sector data ", index);
                return;
            }

            if(!filesystem::exists(strBaseLocation) && filesystem::create_directories(strBaseLocation))
                debug::log(0, FUNCTION, "Generated Path ", strBaseLocation);

            /* Do not replace a missing index if keychain files survived. */
            if(!filesystem::directory_has_no_entries(strBaseLocation, [](std::string_view) { return true; }))
            {
                debug::error(FUNCTION, "missing hashmap index in nonempty or unreadable keychain ", strBaseLocation);
                return;
            }

            /* Generate empty space for new file. */
            const std::vector<uint8_t> vSpace(HASHMAP_TOTAL_BUCKETS * 4, 0);

            /* Write the new disk index .*/
            std::fstream stream(index, std::ios::out | std::ios::binary | std::ios::trunc);
            stream.write(reinterpret_cast<const char*>(vSpace.data()), vSpace.size());
            stream.close();
            if(!stream)
            {
                debug::error(FUNCTION, "could not create hashmap index ", index);
                return;
            }

            /* Debug output showing generation of disk index. */
            debug::log(0, FUNCTION, "Generated Disk Index of ", vSpace.size(), " bytes");
        }

        /* Read the hashmap indexes. */
        else
        {
            /* Build a vector to read the disk index. */
            std::vector<uint8_t> vIndex(HASHMAP_TOTAL_BUCKETS * 2, 0);

            /* Read the disk index bytes. */
            std::fstream stream(index, std::ios::in | std::ios::binary);
            if(!stream.read(reinterpret_cast<char*>(vIndex.data()), vIndex.size()))
            {
                const auto nRead = stream.gcount();
                if(stream.bad() || !stream.eof() || nRead == 0 || nRead % sizeof(uint16_t) != 0)
                {
                    debug::error(FUNCTION, "could not read hashmap index ", index);
                    return;
                }

                /* Older databases could be created with fewer buckets on disk.
                 * Keep readable buckets, but a short index cannot prove emptiness. */
                fShortIndex = true;
                debug::log(1, FUNCTION, "short hashmap index ", index, ": read ", nRead, " of ", vIndex.size(), " bytes");
            }
            stream.close();

            /* Deserialize the values into memory index. */
            /* Visit buckets in reverse so each shard gets the end of its highest referenced slot. */
            for(uint32_t nEnd = HASHMAP_TOTAL_BUCKETS; nEnd > 0; --nEnd)
            {
                const uint32_t nBucket = nEnd - 1;
                std::copy((uint8_t *)&vIndex[nBucket * 2], (uint8_t *)&vIndex[nBucket * 2] + 2, (uint8_t *)&hashmap[nBucket]);
                const uint16_t nShards = hashmap[nBucket];
                nTotalKeys += nShards;
                if(nShards > vRequiredShardSizes.size())
                    vRequiredShardSizes.resize(nShards, uint64_t(nEnd) * HASHMAP_KEY_ALLOCATION);
            }

            /* Debug output showing loading of disk index. */
            debug::log(0, FUNCTION, "Loaded Disk Index of ", vIndex.size(), " bytes and ", nTotalKeys, " keys");
        }

        if(!fAllowEmpty && nTotalKeys == 0)
        {
            debug::error(FUNCTION, "empty hashmap index with existing or unreadable sector data ", index);
            return;
        }

        for(uint32_t nShard = 0; nShard < vRequiredShardSizes.size(); ++nShard)
        {
            const auto shard = NumberedFile(strBaseLocation, KEYCHAIN_FILE_PREFIX, nShard);
            const int64_t nSize = filesystem::size(shard);
            if(nSize < 0 || uint64_t(nSize) < vRequiredShardSizes[nShard])
            {
                debug::error(FUNCTION, "missing, unreadable, or truncated hashmap shard ", shard);
                return;
            }

            if(pvSectorSizes && !ValidateSectorRanges(shard, nShard,
                vRequiredShardSizes[nShard] / HASHMAP_KEY_ALLOCATION, *pvSectorSizes))
                return;
        }

        /* Build the first hashmap index file if it doesn't exist. */
        const std::string file = NumberedFile(strBaseLocation, KEYCHAIN_FILE_PREFIX, 0);
        if(fExistingIndex && nTotalKeys == 0
            && (!NoNumberedFilesFrom(strBaseLocation, KEYCHAIN_FILE_PREFIX, 1)
                || (filesystem::exists(file) && !IsZeroFilled(file))))
        {
            debug::error(FUNCTION, "hashmap files do not match empty index ", index);
            return;
        }

        if(!filesystem::exists(file))
        {
            if(nTotalKeys != 0 || !NoNumberedFilesFrom(strBaseLocation, KEYCHAIN_FILE_PREFIX, 0))
            {
                debug::error(FUNCTION, "missing or unreadable first hashmap file ", file);
                return;
            }

            /* Build a vector with empty bytes to flush to disk. */
            std::vector<uint8_t> vSpace(static_cast<std::size_t>(HASHMAP_TOTAL_BUCKETS) * HASHMAP_KEY_ALLOCATION, 0);

            /* Flush the empty keychain file to disk. */
            std::fstream stream(file, std::ios::out | std::ios::binary | std::ios::trunc);
            stream.write((char*)&vSpace[0], vSpace.size());
            stream.close();
            if(!stream)
            {
                debug::error(FUNCTION, "could not create hashmap file ", file);
                return;
            }

            /* Debug output showing generating of the hashmap file. */
            debug::log(0, FUNCTION, "Generated Disk Hash Map 0 of ", vSpace.size(), " bytes");
        }

        /* Create the stream index object. */
        auto indexStream = std::make_unique<std::fstream>(index, std::ios::in | std::ios::out | std::ios::binary);
        auto keyStream = std::make_unique<std::fstream>(file, std::ios::in | std::ios::out | std::ios::binary);
        if(!*indexStream || !*keyStream)
        {
            debug::error(FUNCTION, "could not open hashmap files in ", strBaseLocation);
            return;
        }

        /* Load the stream object into the stream LRU cache. */
        pindex = indexStream.release();
        fileCache->Put(0, keyStream.release());
        indexState = fShortIndex ? IndexState::Short : IndexState::Complete;
    }


    /* Read a key index from the disk hashmaps. */
    bool BinaryHashMap::Get(const std::vector<uint8_t>& vKey, SectorKey &cKey)
    {
        LOCK(KEY_MUTEX);
        if(indexState == IndexState::Unusable)
            return false;

        /* Get the assigned bucket for the hashmap. */
        uint32_t nBucket = GetBucket(vKey);

        /* Get the file binary position. */
        uint32_t nFilePos = nBucket * HASHMAP_KEY_ALLOCATION;

        /* Set the cKey return value non compressed. */
        cKey.vKey = vKey;

        /* Compress any keys larger than max size. */
        std::vector<uint8_t> vKeyCompressed = vKey;
        CompressKey(vKeyCompressed, HASHMAP_MAX_KEY_SIZE);

        /* Reverse iterate the linked file list from hashmap to get most recent keys first. */
        std::vector<uint8_t> vBucket(HASHMAP_KEY_ALLOCATION, 0);
        for(int16_t i = hashmap[nBucket] - 1; i >= 0; --i)
        {
            /* Find the file stream for LRU cache. */
            std::fstream *pstream;
            if(!fileCache->Get(i, pstream))
            {
                /* Set the new stream pointer. */
                std::string filename = NumberedFile(strBaseLocation, KEYCHAIN_FILE_PREFIX, i);

                pstream = new std::fstream(filename, std::ios::in | std::ios::out | std::ios::binary);
                if(!pstream->is_open())
                {
                    delete pstream;
                    continue;
                }

                /* If file not found add to LRU cache. */
                fileCache->Put(i, pstream);
            }

            /* Check that file is open. */
            if(!pstream->is_open())
                pstream->open(NumberedFile(strBaseLocation, KEYCHAIN_FILE_PREFIX, i), std::ios::in | std::ios::out | std::ios::binary);

            /* Seek to the hashmap index in file. */
            pstream->seekg(nFilePos, std::ios::beg);

            /* Read the bucket binary data from file stream */
            pstream->read((char*) &vBucket[0], vBucket.size());

            /* Check if this bucket has the key */
            if(std::equal(vBucket.begin() + 13, vBucket.begin() + 13 + vKeyCompressed.size(), vKeyCompressed.begin()))
            {
                /* Deserialie key and return if found. */
                DataStream ssKey(vBucket, SER_LLD, DATABASE_VERSION);
                ssKey >> cKey;

                /* Check if the key is ready. */
                if(!cKey.Ready())
                    continue;

                /* Debug Output of Sector Key Information. */
                if(config::nVerbose >= 4)
                    debug::log(4, FUNCTION, "State: ", cKey.nState == STATE::READY ? "Valid" : "Invalid",
                        " | Length: ", cKey.nLength,
                        " | Bucket ", nBucket,
                        " | Location: ", nFilePos,
                        " | File: ", hashmap[nBucket] - 1,
                        " | Sector File: ", cKey.nSectorFile,
                        " | Sector Size: ", cKey.nSectorSize,
                        " | Sector Start: ", cKey.nSectorStart, "\n",
                        HexStr(vKeyCompressed.begin(), vKeyCompressed.end(), true));

                return true;
            }
        }

        return false;
    }


    /* Write a key to the disk hashmaps. */
    bool BinaryHashMap::Put(const SectorKey& cKey)
    {
        LOCK(KEY_MUTEX);
        if(indexState == IndexState::Unusable)
            return debug::error(FUNCTION, "cannot write to an unusable hashmap index");

        /* Get the assigned bucket for the hashmap. */
        uint32_t nBucket = GetBucket(cKey.vKey);

        /* Get the file binary position. */
        uint32_t nFilePos = nBucket * HASHMAP_KEY_ALLOCATION;

        /* Compress any keys larger than max size. */
        std::vector<uint8_t> vKeyCompressed = cKey.vKey;
        CompressKey(vKeyCompressed, HASHMAP_MAX_KEY_SIZE);

        /* Handle if not in append mode which will update the key. */
        if(!(nFlags & FLAGS::APPEND))
        {
            /* Reverse iterate the linked file list from hashmap to get most recent keys first. */
            std::vector<uint8_t> vBucket(HASHMAP_KEY_ALLOCATION, 0);
            for(int16_t i = hashmap[nBucket] - 1; i >= 0; --i)
            {
                /* Find the file stream for LRU cache. */
                std::fstream* pstream;
                if(!fileCache->Get(i, pstream))
                {
                    std::string filename = NumberedFile(strBaseLocation, KEYCHAIN_FILE_PREFIX, i);

                    /* Set the new stream pointer. */
                    pstream = new std::fstream(filename, std::ios::in | std::ios::out | std::ios::binary);
                    if(!pstream->is_open())
                    {
                        delete pstream;
                        return debug::error(FUNCTION, "couldn't create hashmap object at: ",
                            filename, " (", strerror(errno), ")");
                    }

                    /* If file not found add to LRU cache. */
                    fileCache->Put(i, pstream);
                }

                /* Check that file is open. */
                if(!pstream->is_open())
                    pstream->open(NumberedFile(strBaseLocation, KEYCHAIN_FILE_PREFIX, i), std::ios::in | std::ios::out | std::ios::binary);

                /* Seek to the hashmap index in file. */
                pstream->seekg (nFilePos, std::ios::beg);

                /* Read the bucket binary data from file stream */
                pstream->read((char*) &vBucket[0], vBucket.size());

                /* Check if this bucket has the key or is in an empty state. */
                if(vBucket[0] == STATE::EMPTY || std::equal(vBucket.begin() + 13, vBucket.begin() + 13 + vKeyCompressed.size(), vKeyCompressed.begin()))
                {
                    /* Serialize the key and return if found. */
                    DataStream ssKey(SER_LLD, DATABASE_VERSION);
                    ssKey << cKey;

                    /* Serialize the key into the end of the vector. */
                    ssKey.write((char*)&vKeyCompressed[0], vKeyCompressed.size());

                    /* Find the file stream for LRU cache. */
                    std::fstream* pstream;
                    if(!fileCache->Get(i, pstream))
                    {
                        std::string filename = NumberedFile(strBaseLocation, KEYCHAIN_FILE_PREFIX, i);

                        /* Set the new stream pointer. */
                        pstream = new std::fstream(filename, std::ios::in | std::ios::out | std::ios::binary);
                        if(!pstream->is_open())
                        {
                            delete pstream;
                            return debug::error(FUNCTION, "couldn't create hashmap object at: ",
                                filename, " (", strerror(errno), ")");
                        }

                        /* If file not found add to LRU cache. */
                        fileCache->Put(i, pstream);
                    }

                    /* Check that file is open. */
                    if(!pstream->is_open())
                        pstream->open(NumberedFile(strBaseLocation, KEYCHAIN_FILE_PREFIX, i), std::ios::in | std::ios::out | std::ios::binary);


                    /* Handle the disk writing operations. */
                    pstream->seekp (nFilePos, std::ios::beg);
                    pstream->write((char*)&ssKey.Bytes()[0], ssKey.size());
                    pstream->flush();


                    /* Debug Output of Sector Key Information. */
                    if(config::nVerbose >= 4)
                        debug::log(4, FUNCTION, "State: ", cKey.nState == STATE::READY ? "Valid" : "Invalid",
                            " | Length: ", cKey.nLength,
                            " | Bucket ", nBucket,
                            " | Location: ", nFilePos,
                            " | File: ", hashmap[nBucket] - 1,
                            " | Sector File: ", cKey.nSectorFile,
                            " | Sector Size: ", cKey.nSectorSize,
                            " | Sector Start: ", cKey.nSectorStart, "\n",
                            HexStr(vKeyCompressed.begin(), vKeyCompressed.end(), true));

                    return true;
                }
            }
        }

        /* Create a new disk hashmap object in linked list if it doesn't exist. */
        std::string file = NumberedFile(strBaseLocation, KEYCHAIN_FILE_PREFIX, hashmap[nBucket]);
        if(!filesystem::exists(file))
        {
            /* Blank vector to write empty space in new disk file. */
            std::vector<uint8_t> vSpace(HASHMAP_KEY_ALLOCATION, 0);

            /* Write the blank data to the new file handle. */
            std::ofstream stream(file, std::ios::out | std::ios::binary | std::ios::app);
            if(!stream)
                return debug::error(FUNCTION, strerror(errno));

            for(uint32_t i = 0; i < HASHMAP_TOTAL_BUCKETS; ++i)
                stream.write((char*)&vSpace[0], vSpace.size());

            //stream.flush();
            stream.close();
        }

        /* Read the State and Size of Sector Header. */
        DataStream ssKey(SER_LLD, DATABASE_VERSION);
        ssKey << cKey;

        /* Serialize the key into the end of the vector. */
        ssKey.write((char*)&vKeyCompressed[0], vKeyCompressed.size());

        /* Find the file stream for LRU cache. */
        std::fstream* pstream;
        if(!fileCache->Get(hashmap[nBucket], pstream))
        {
            /* Set the new stream pointer. */
            pstream = new std::fstream(file, std::ios::in | std::ios::out | std::ios::binary);
            if(!pstream->is_open())
            {
                delete pstream;
                return debug::error(FUNCTION, "Failed to generate file object");
            }

            /* If not in cache, add to the LRU. */
            fileCache->Put(hashmap[nBucket], pstream);
        }

        /* Check that file is open. */
        if(!pstream->is_open())
            pstream->open(file, std::ios::in | std::ios::out | std::ios::binary);

        /* Flush the key file to disk. */
        pstream->seekp (nFilePos, std::ios::beg);
        pstream->write((char*)&ssKey.Bytes()[0], ssKey.size());
        pstream->flush();

        /* Check index file handle is open. */
        if(!pindex->is_open())
            pindex->open(strBaseLocation + KEYCHAIN_FILE_PREFIX + "index", std::ios::in | std::ios::out | std::ios::binary);

        /* Seek to the index position. */
        pindex->seekp((nBucket * 2), std::ios::beg);

        /* Write the index to disk. */
        uint16_t nIndex = ++hashmap[nBucket];

        /* Get the bucket data. */
        std::vector<uint8_t> vBucket((uint8_t*)&nIndex, (uint8_t*)&nIndex + 2);

        /* Write the index into hashmap. */
        pindex->write((char*)&vBucket[0], vBucket.size());
        pindex->flush();

        /* Debug Output of Sector Key Information. */
        if(config::nVerbose >= 4)
            debug::log(4, FUNCTION, "State: ", cKey.nState == STATE::READY ? "Valid" : "Invalid",
                " | Length: ", cKey.nLength,
                " | Bucket ", nBucket,
                " | Hashmap ", hashmap[nBucket],
                " | Location: ", nFilePos,
                " | File: ", hashmap[nBucket] - 1,
                " | Sector File: ", cKey.nSectorFile,
                " | Sector Size: ", cKey.nSectorSize,
                " | Sector Start: ", cKey.nSectorStart,
                " | Key: ",  HexStr(vKeyCompressed.begin(), vKeyCompressed.end()));

        return true;
    }


    /* Flush all buffers to disk if using ACID transaction. */
    void BinaryHashMap::Flush()
    {
        if(indexState == IndexState::Unusable)
            return;

        /* Check index file handle is open. */
        if(!pindex->is_open())
            pindex->open(strBaseLocation + KEYCHAIN_FILE_PREFIX + "index", std::ios::in | std::ios::out | std::ios::binary);

        /* Flush the index files. */
        pindex->flush();

        /* Iterate the linked list until end. */
        TemplateNode<uint16_t, std::fstream*>* pnode = fileCache->pfirst;
        while(pnode && pnode->pnext)
        {
            /* Flush to disk. */
            pnode->Data->flush();

            /* Set to next. */
            pnode = pnode->pnext;
        }
    }


    /*  Erase a key from the disk hashmaps.
     *  TODO: This should be optimized further. */
    bool BinaryHashMap::Erase(const std::vector<uint8_t> &vKey)
    {
        LOCK(KEY_MUTEX);

        /* Get the assigned bucket for the hashmap. */
        uint32_t nBucket = GetBucket(vKey);

        /* Get the file binary position. */
        uint32_t nFilePos = nBucket * HASHMAP_KEY_ALLOCATION;

        /* Compress any keys larger than max size. */
        std::vector<uint8_t> vKeyCompressed = vKey;
        CompressKey(vKeyCompressed, HASHMAP_MAX_KEY_SIZE);

        /* Reverse iterate the linked file list from hashmap to get most recent keys first. */
        std::vector<uint8_t> vBucket(HASHMAP_KEY_ALLOCATION, 0);
        for(int16_t i = hashmap[nBucket] - 1; i >= 0; --i)
        {
            /* Find the file stream for LRU cache. */
            std::fstream* pstream;
            if(!fileCache->Get(i, pstream))
            {
                /* Set the new stream pointer. */
                pstream = new std::fstream(
                  NumberedFile(strBaseLocation, KEYCHAIN_FILE_PREFIX, i),
                  std::ios::in | std::ios::out | std::ios::binary);

                /* If file not found add to LRU cache. */
                fileCache->Put(i, pstream);
            }

            /* Seek to the hashmap index in file. */
            pstream->seekg (nFilePos, std::ios::beg);

            /* Read the bucket binary data from file stream */
            pstream->read((char*) &vBucket[0], vBucket.size());

            /* Check if this bucket has the key */
            if(std::equal(vBucket.begin() + 13, vBucket.begin() + 13 + vKeyCompressed.size(), vKeyCompressed.begin()))
            {
                /* Deserialize key and return if found. */
                DataStream ssKey(vBucket, SER_LLD, DATABASE_VERSION);
                SectorKey cKey;
                ssKey >> cKey;

                /* Seek to the hashmap index in file. */
                pstream->seekp (nFilePos, std::ios::beg);

                /* Read the bucket binary data from file stream */
                std::vector<uint8_t> vEmpty(HASHMAP_KEY_ALLOCATION, 0);
                pstream->write((char*) &vEmpty[0], vEmpty.size());
                pstream->flush();

                /* Debug Output of Sector Key Information. */
                if(config::nVerbose >= 4)
                    debug::log(4, FUNCTION, "Erased State: ", cKey.nState == STATE::READY ? "Valid" : "Invalid",
                        " | Length: ", cKey.nLength,
                        " | Bucket ", nBucket,
                        " | Location: ", nFilePos,
                        " | File: ", hashmap[nBucket] - 1,
                        " | Sector File: ", cKey.nSectorFile,
                        " | Sector Size: ", cKey.nSectorSize,
                        " | Sector Start: ", cKey.nSectorStart,
                        " | Key: ", HexStr(vKeyCompressed.begin(), vKeyCompressed.end()));

                return true;
            }
        }

        return false;
    }


    /* Restore an index in the hashmap if it is found. */
    bool BinaryHashMap::Restore(const std::vector<uint8_t> &vKey)
    {
        LOCK(KEY_MUTEX);

        /* Get the assigned bucket for the hashmap. */
        uint32_t nBucket = GetBucket(vKey);

        /* Get the file binary position. */
        uint32_t nFilePos = nBucket * HASHMAP_KEY_ALLOCATION;

        /* Compress any keys larger than max size. */
        std::vector<uint8_t> vKeyCompressed = vKey;
        CompressKey(vKeyCompressed, HASHMAP_MAX_KEY_SIZE);

        /* Reverse iterate the linked file list from hashmap to get most recent keys first. */
        std::vector<uint8_t> vBucket(HASHMAP_KEY_ALLOCATION, 0);
        for(int16_t i = hashmap[nBucket] - 1; i >= 0; --i)
        {
            /* Find the file stream for LRU cache. */
            std::fstream* pstream;
            if(!fileCache->Get(i, pstream))
            {
                /* Set the new stream pointer. */
                pstream = new std::fstream(
                  NumberedFile(strBaseLocation, KEYCHAIN_FILE_PREFIX, i),
                  std::ios::in | std::ios::out | std::ios::binary);

                /* If file not found add to LRU cache. */
                fileCache->Put(i, pstream);
            }

            /* Seek to the hashmap index in file. */
            pstream->seekg (nFilePos, std::ios::beg);

            /* Read the bucket binary data from file stream */
            pstream->read((char*) &vBucket[0], vBucket.size());

            /* Check if this bucket has the key */
            if(std::equal(vBucket.begin() + 13, vBucket.begin() + 13 + vKeyCompressed.size(), vKeyCompressed.begin()))
            {
                /* Deserialize key and return if found. */
                DataStream ssKey(vBucket, SER_LLD, DATABASE_VERSION);
                SectorKey cKey;
                ssKey >> cKey;

                /* Skip over keys that are already erased. */
                if(cKey.Ready())
                    return true;

                /* Seek to the hashmap index in file. */
                pstream->seekp (nFilePos, std::ios::beg);

                /* Read the bucket binary data from file stream */
                std::vector<uint8_t> vReady(STATE::READY);
                pstream->write((char*) &vReady[0], vReady.size());
                pstream->flush();

                /* Debug Output of Sector Key Information. */
                if(config::nVerbose >= 4)
                    debug::log(4, FUNCTION, "Restored State: ", cKey.nState == STATE::READY ? "Valid" : "Invalid",
                        " | Length: ", cKey.nLength,
                        " | Bucket ", nBucket,
                        " | Location: ", nFilePos,
                        " | File: ", hashmap[nBucket] - 1,
                        " | Sector File: ", cKey.nSectorFile,
                        " | Sector Size: ", cKey.nSectorSize,
                        " | Sector Start: ", cKey.nSectorStart,
                        " | Key: ", HexStr(vKeyCompressed.begin(), vKeyCompressed.end()));

                return true;
            }
        }

        return false;
    }
}
