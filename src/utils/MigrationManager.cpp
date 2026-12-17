#include "MigrationManager.hpp"
#include "GDPSMain.hpp"

#include <wunexomeow.server_api/ServerAPIEvents.hpp>
#include <asp/fs/fs.hpp>
#include <asp/fs/std.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/general.hpp>
#include <set>

namespace {
    namespace fs = std::filesystem;
    using ServerList = std::map<int, GDPSTypes::Server>;
    constexpr auto importKey = "original-switcher-imported";

    auto originalSavedValues() {
        return dirs::getModsSaveDir() / "km7dev.gdps-switcher" / "saved.json";
    }

    bool hasLocalServers() {
        return !Mod::get()->getSavedValue<ServerList>("servers").empty();
    }

    Result<> saveImport(const matjson::Value& imported) {
        GEODE_UNWRAP_INTO(auto live, (dirs::getSaveDir() / "gdpses").toStdPath());
        auto backup = live.parent_path() / "gdpses.bak";
        auto staging = live.parent_path() / "gdpses.import-tmp";
        try {
            if (fs::is_symlink(fs::symlink_status(live)) || !fs::is_directory(live)) {
                return Err("gdpses is not a regular directory.");
            }
            if (fs::symlink_status(backup).type() != fs::file_type::not_found) {
                return Err("gdpses.bak already exists. Move that backup elsewhere before retrying.");
            }
            for (const auto& entry : fs::recursive_directory_iterator(live)) {
                auto status = entry.symlink_status();
                if (!fs::is_directory(status) && !fs::is_regular_file(status)) {
                    return Err("gdpses contains a link or another unsupported file type.");
                }
            }
            if (!fs::create_directory(staging)) {
                return Err("gdpses.import-tmp already exists. Check that folder before retrying.");
            }
        } catch (const fs::filesystem_error& error) {
            return Err("Could not prepare the save backup: {}", error.what());
        }

        // Prepare the working copy before moving the original out of the way.
        bool originalMoved = false;
        try {
            fs::copy(live, staging, fs::copy_options::recursive);
            fs::rename(live, backup);
            originalMoved = true;
            fs::rename(staging, live);
        } catch (const fs::filesystem_error& error) {
            std::error_code rollback;
            if (originalMoved) fs::rename(backup, live, rollback);
            std::error_code cleanup;
            fs::remove_all(staging, cleanup);
            if (rollback) {
                return Err("Could not restore gdpses. Your original saves are in gdpses.bak: {}", rollback.message());
            }
            return Err("Could not back up gdpses: {}", error.what());
        }

        auto written = utils::file::writeStringSafe(Mod::get()->getSaveDir() / "saved.json", imported.dump());
        if (!written) {
            // Restore the pre-import layout so a failed write can be retried.
            std::error_code rollback;
            fs::rename(live, staging, rollback);
            if (!rollback) {
                fs::rename(backup, live, rollback);
                if (rollback) {
                    std::error_code restoreCopy;
                    fs::rename(staging, live, restoreCopy);
                } else {
                    std::error_code cleanup;
                    fs::remove_all(staging, cleanup);
                }
            }
            if (rollback) {
                return Err("Could not write the server list or restore gdpses. Your original saves are in gdpses.bak: {}", rollback.message());
            }
            return Err("Could not write the imported server list: {}", written.unwrapErr());
        }
        return Ok();
    }

    Result<> importOriginal() {
        auto mod = Mod::get();
        if (hasLocalServers() || mod->getSavedValue<bool>(importKey)) {
            return Err("This installation already has a server list.");
        }

        GEODE_UNWRAP_INTO(auto original, utils::file::readJson(originalSavedValues()));
        const auto& list = std::as_const(original)["servers"];
        if (!list.isArray() || list.size() == 0) {
            return Err("No saved servers were found in the original mod.");
        }

        std::vector<GDPSTypes::Server> entries;
        std::set<int> reservedIds;
        size_t entryNumber = 0;
        for (const auto& value : list) {
            ++entryNumber;
            auto id = value["id"].asInt().unwrapOr(-1);
            // The fork creates the built-in RobTop entry itself.
            if (id == ServerID::RobTop) continue;

            GEODE_UNWRAP_INTO(auto server, value.as<GDPSTypes::Server>());
            const auto& folder = server.saveDir;
            if (id < 0 || !std::in_range<int>(id) || !value["name"].isString() || !value["url"].isString() ||
                !value["saveDir"].isString() || folder.empty() || folder.ends_with('.') || folder.ends_with(' ') ||
                folder.find_first_of("/\\:") != std::string::npos || folder.find('\0') != std::string::npos) {
                return Err("Entry #{} in the original server list has invalid server data or an unsafe save directory.", entryNumber);
            }
            reservedIds.insert(server.id);
            entries.push_back(std::move(server));
        }

        ServerList servers;
        int64_t nextFreeId = 0;
        // The original loader keeps the last entry for each ID. Preserve that
        // ID so the saved selection still points to the same server.
        for (auto& server : entries | std::views::reverse) {
            if (servers.contains(server.id)) {
                while (std::in_range<int>(nextFreeId) && reservedIds.contains(static_cast<int>(nextFreeId))) {
                    ++nextFreeId;
                }
                if (!std::in_range<int>(nextFreeId)) return Err("No free server IDs are available for import.");
                server.id = static_cast<int>(nextFreeId++);
            }
            servers.emplace(server.id, std::move(server));
        }

        auto selected = std::as_const(original)["current"].asInt().unwrapOr(ServerID::RobTop);
        auto current = std::in_range<int>(selected) && servers.contains(static_cast<int>(selected))
            ? static_cast<int>(selected) : ServerID::RobTop;
        auto imported = mod->getSaveContainerConst();
        imported["servers"] = servers;
        imported["current"] = current;
        imported[importKey] = true;

        GEODE_UNWRAP(saveImport(imported));
        mod->getSaveContainer() = std::move(imported);
        for (auto& [id, server] : servers) {
            GDPSMain::get()->m_servers[id] = std::make_shared<GDPSTypes::Server>(std::move(server));
        }
        return Ok();
    }
}

void MigrationManager::offerOriginalImport() {
    static bool checked = false;
    if (checked) return;
    checked = true;
    if (Mod::get()->getSavedValue<bool>(importKey) || hasLocalServers()) return;

    auto original = utils::file::readJson(originalSavedValues());
    if (!original) return;
    const auto& list = std::as_const(original.unwrap())["servers"];
    if (!list.isArray() || list.size() <= 0) return;

    geode::queueInMainThread([] {
        createQuickPopup("Import GDPS saves?",
            "Saved servers from the original GDPS Switcher were found. Import them and keep the original game saves in gdpses.bak?",
            "Later", "Import", [](auto, bool confirmed) {
                if (!confirmed) return;
                if (auto result = importOriginal(); !result) {
                    FLAlertLayer::create("Import failed", result.unwrapErr(), "OK")->show();
                    return;
                }
                createQuickPopup("Import complete",
                    "Your servers were imported and the original saves are in gdpses.bak. Restart to load the selected server.",
                    "Later", "Restart", [](auto, bool restart) {
                        if (restart) utils::game::restart(true, false);
                    });
            });
    });
}

Result<> MigrationManager::setup() {
    auto savePath = dirs::getSaveDir() / "gdpses";

    if (auto result = asp::fs::createDirAll(savePath); !result) {
        return Err("Failed to create directory '{}': {}", savePath, result.unwrapErr());
    }

    if (Mod::get()->getSavedValue<bool>("1.4.0-migration") != true) {
        migrateData();
    }

    return Ok();
}

std::string MigrationManager::urlToFilenameSafe(std::string_view url) {
    std::string ret = "";
    ret.reserve(url.size());
    for (char c : url) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == '_') {
            ret += c;
        } else {
            ret += '_';
        }
    }
    return ret;
}

void MigrationManager::migrateData() {
    auto savePath = dirs::getSaveDir();

    auto main = GDPSMain::get();
    auto oldSel = Mod::get()->getSavedValue<std::string>("server", "https://www.boomlings.com/database/");

    for (auto& old : Mod::get()->getSavedValue<std::vector<GDPSTypes::OldServer>>("saved-servers")) {
        auto serv = fromOldServer(old);
        int id = serv.id;
        main->m_servers[id] = std::make_shared<GDPSTypes::Server>(std::move(serv));
        if (oldSel == main->m_servers[id]->url) {
            main->m_currentServer = id;
            ServerAPIEvents::updateServer(main->m_serverApiId, main->m_servers[id]->url, 0, Mod::get());
            Mod::get()->setSavedValue<int>("current", id);
        }
    }

    
    GDPSMain::get()->save();

    auto gdpsPath = savePath / "gdpses";

    auto entries = asp::fs::iterDir(savePath);
    if (!entries) {
        log::error("Failed to list legacy saves in '{}': {}", savePath, entries.unwrapErr());
        return;
    }
    for (auto result : entries.unwrap()) {
        if (!result) {
            log::error("Failed to read entry in '{}': {}", savePath, result.unwrapErr());
            continue;
        }
        const auto& entry = result.unwrap();
        if (!entry.isFile()) continue;

        auto fname = entry.path.filename().value_or(asp::fs::PathView{}).view();
        if ((!fname.starts_with("CCGameManager-") && !fname.starts_with("CCLocalLevels-")) || entry.path.extension() != "dat") {
            continue;
        }

        auto start = fname.find('-') + 1;
        auto end = fname.rfind(".dat");
        if (start == std::string::npos || end == std::string::npos || start >= end) continue;

        auto name = std::string(fname.substr(start, end - start));
        auto isBackup = name.ends_with("2");
        if (isBackup) {
            name.erase(name.length() - 1);
        }

        auto dir = gdpsPath / name;
        if (auto result = asp::fs::createDirAll(dir); !result) {
            log::error("Failed to create directory '{}': {}", dir, result.unwrapErr());
            continue;
        }

        auto newName = fmt::format("{}{}{}", fname.substr(0, start - 1), isBackup ? "2" : "", fname.substr(end));
        auto newPath = dir / newName;

        if (auto result = asp::fs::rename(entry.path, newPath); !result) {
            log::error("Failed to move file '{}' to '{}': {}", fname, newPath, result.unwrapErr());
        }
    }
    Mod::get()->setSavedValue<bool>("1.4.0-migration", true);
}

GDPSTypes::Server MigrationManager::fromOldServer(GDPSTypes::OldServer server) {
    GDPSTypes::Server ret = GDPSTypes::Server();
    int i = 0;
    for (auto &[id, server] : GDPSMain::get()->m_servers) {
        if (id == i) {
            i++;
        }
    }
    ret.id = i;
    ret.name = server.name;
    ret.url = server.url;
    ret.saveDir = urlToFilenameSafe(server.url);
    return ret;
}

$on_mod(Loaded) {
    auto sm = std::make_unique<MigrationManager>();
    auto a = sm->setup();
}
