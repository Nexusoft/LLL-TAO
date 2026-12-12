#pragma once

#include <Util/include/debug.h>
#include <Util/include/filesystem.h>

#include <charconv>
#include <iomanip>
#include <string>
#include <string_view>

namespace LLD
{
    inline constexpr char SECTOR_FILE_PREFIX[] = "_block.";
    inline constexpr char KEYCHAIN_FILE_PREFIX[] = "_hashmap.";

    inline std::string NumberedFile(const std::string& path, const char* prefix, uint32_t number)
    {
        return debug::safe_printstr(path, prefix, std::setfill('0'), std::setw(5), number);
    }

    inline bool NoNumberedFilesFrom(const std::string& path, std::string_view prefix, uint32_t first)
    {
        return filesystem::directory_has_no_entries(path, [&](std::string_view name)
        {
            if(!name.starts_with(prefix))
                return false;

            name.remove_prefix(prefix.size());
            uint32_t number = 0;
            const auto end = name.data() + name.size();
            const auto result = std::from_chars(name.data(), end, number);
            return result.ptr == end && (result.ec == std::errc::result_out_of_range
                || (result.ec == std::errc{} && number >= first));
        });
    }
}
