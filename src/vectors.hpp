#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace ogccdb_gen {

/// Usage text of the `vectors` command.
extern const std::string_view kVectorsUsage;

/// `ogccdb-gen vectors <cdb> ...`: imports GIS vector files as CDB vector
/// tiles. Returns the exit code; throws UsageError for a bad command line.
int vectors(const std::filesystem::path& cdb, const std::vector<std::string>& args);

}  // namespace ogccdb_gen
