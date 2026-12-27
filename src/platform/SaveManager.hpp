#pragma once

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_set>

#include <nlohmann/json.hpp>

namespace artc {

struct SaveSlotInfo {
    int slot = 0;
    bool exists = false;
    std::string title;
    std::string speaker;
    std::string text;
    std::string saved_at;
    std::string script;
    std::string thumbnail;
};

class SaveManager {
public:
    static constexpr int kSlotsPerPage = 12;
    static constexpr int kPageCount = 10;
    static constexpr int kSlotCount = kSlotsPerPage * kPageCount;

    explicit SaveManager(std::filesystem::path directory);

    const std::filesystem::path& directory() const { return directory_; }
    std::array<SaveSlotInfo, kSlotsPerPage> list_page(int page) const;
    std::array<SaveSlotInfo, kSlotsPerPage> list() const { return list_page(1); }

    std::optional<nlohmann::json> load(int slot) const;
    bool save(int slot, const nlohmann::json& state, const std::string& thumbnail = {});
    bool erase(int slot);
    int latest_slot() const;

    std::unordered_set<std::string> load_read_lines() const;
    bool save_read_lines(const std::unordered_set<std::string>& lines) const;

    std::filesystem::path json_path(int slot) const;
    std::filesystem::path thumbnail_path(int slot) const;

private:
    std::filesystem::path directory_;
    static bool valid_slot(int slot);
};

}  // namespace artc
