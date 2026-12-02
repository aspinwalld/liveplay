// ============================================================================
// service_principal_test.cpp - the service plugins' own credential (OSC WP3).
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed. UserStore::issue_service_token must give an API token
// that the server accepts like any other (operator tier, never an admin), and
// that exists only in this process:
//   * nothing is written when it is issued, and users.json never holds it,
//     however often the file is rewritten afterwards;
//   * the token list and an export never show it;
//   * it can't be renamed or revoked, and an import (merge or replace) leaves
//     it working; an imported file can't carry its id;
//   * a store loaded from the file afterwards doesn't know it;
//   * recording "last used" for it writes nothing.
// ============================================================================
#include "liveplay/core/user_store.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>

namespace fs = std::filesystem;
using liveplay::core::UserRole;
using liveplay::core::UserStore;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what,
                detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

static std::string read_file(const fs::path& p) {
    std::ifstream in{p, std::ios::binary};
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

// The id spelled inside a token string: lpk1_<id>_<secret>.
static std::string id_of(const std::string& token) {
    const auto start = std::string{liveplay::core::kApiTokenPrefix}.size();
    const auto sep   = token.find('_', start);
    return sep == std::string::npos ? std::string{} : token.substr(start, sep - start);
}

int main() {
    std::mt19937_64 rng{std::random_device{}()};
    const fs::path dir = fs::temp_directory_path() /
                         ("liveplay-service-principal-test-" + std::to_string(rng()));
    fs::create_directories(dir);
    const fs::path file = dir / "users.json";

    UserStore store;
    store.set_path(file);
    store.load();   // no file: the open posture

    // ---- What it is -----------------------------------------------------------
    const std::string token = store.issue_service_token("OSC");
    const std::string id    = id_of(token);
    check("a service token is issued with the login off", !token.empty());
    check("...as an API token", token.rfind(std::string{liveplay::core::kApiTokenPrefix}, 0) == 0,
          token.substr(0, 14));
    check("...with an id no stored token can have", id.rfind("service-", 0) == 0, id);
    check("issuing it writes nothing", !fs::exists(file));
    {
        const auto p = store.verify_token(token);
        check("it verifies", p.has_value());
        check("...as an API token named OSC, at the operator tier",
              p && p->is_api() && p->name == "OSC" && p->role == UserRole::Operator && !p->is_admin());
        check("...under its own id", p && p->id == id);
    }
    {
        // The secret's FIRST character: every one of its bits counts. The last
        // one of a 32-byte secret carries two unused bits, and libsodium reads
        // a non-canonical spelling as the same bytes, so changing it can leave
        // the token valid.
        std::string bad = token;
        const auto first = token.find('_', std::string{liveplay::core::kApiTokenPrefix}.size()) + 1;
        bad[first] = bad[first] == 'A' ? 'B' : 'A';
        check("a token one character off does not verify", !store.verify_token(bad).has_value());
        check("...nor its id with another secret",
              !store.verify_token(std::string{liveplay::core::kApiTokenPrefix} + id +
                                  "_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA").has_value());
    }

    // ---- With the login on, beside a stored token ------------------------------
    std::string admin_id;
    check("an administrator is added (the login is on)",
          store.add_user("admin", "service-test-pass", UserRole::Admin, &admin_id) == UserStore::Result::Ok &&
              store.auth_required());
    UserStore::ApiToken companion;
    std::string companion_secret;
    check("a stored API token is issued beside it",
          store.create_api_token("Companion", admin_id, &companion, &companion_secret) ==
              UserStore::Result::Ok);
    check("the service token still verifies with the login on", store.verify_token(token).has_value());
    check("the stored token verifies too", store.verify_token(companion_secret).has_value());

    const auto listed = store.api_tokens();
    check("the token list shows only the stored token",
          listed.size() == 1 && listed[0].name == "Companion",
          std::to_string(listed.size()) + " listed");

    const std::string on_disk = read_file(file);
    check("users.json holds the stored token", on_disk.find(companion.id) != std::string::npos);
    check("...and not the service token, its id or its name",
          on_disk.find(id) == std::string::npos && on_disk.find("\"OSC\"") == std::string::npos &&
              on_disk.find("service-") == std::string::npos);

    const std::string exported = store.export_json().dump();
    check("an export holds the stored token and not the service token",
          exported.find(companion.id) != std::string::npos && exported.find(id) == std::string::npos &&
              exported.find("service-") == std::string::npos);

    // ---- Nothing that names a token reaches it ---------------------------------
    check("it can't be renamed", store.rename_api_token(id, "Mine") == UserStore::Result::NoSuchToken);
    check("it can't be revoked", store.revoke_api_token(id) == UserStore::Result::NoSuchToken);
    check("...and still verifies after both", store.verify_token(token).has_value());

    {
        const auto before = read_file(file);
        store.note_api_token_use(id);
        check("recording its use writes nothing", read_file(file) == before);
    }

    // ---- Imports -----------------------------------------------------------------
    {
        UserStore::ImportReport report;
        std::string detail;
        const auto r = store.import_json(store.export_json(), UserStore::ImportMode::Replace, &report, &detail);
        check("an import replacing every account and token succeeds", r == UserStore::Result::Ok, detail);
        check("...and the service token still verifies", store.verify_token(token).has_value());
        check("...and is still not listed", store.api_tokens().size() == 1);
    }
    {
        nlohmann::json file_in = store.export_json();
        nlohmann::json forged  = file_in["apiTokens"][0];
        forged["id"]   = id;
        forged["name"] = "Forged";
        file_in["apiTokens"].push_back(forged);
        UserStore::ImportReport report;
        std::string detail;
        const auto r = store.import_json(file_in, UserStore::ImportMode::Merge, &report, &detail);
        check("an imported file can't carry the service token's id", r == UserStore::Result::BadImport,
              std::string{UserStore::describe(r)} + ": " + detail);
        check("...and the service token still verifies", store.verify_token(token).has_value());
    }

    // ---- Each call is its own, and none outlives the process -----------------------
    const std::string second = store.issue_service_token("OSC");
    check("a second call issues a different token", second != token && id_of(second) != id);
    check("...and both verify", store.verify_token(second).has_value() && store.verify_token(token).has_value());
    check("revoking the stored token leaves the service tokens working",
          store.revoke_api_token(companion.id) == UserStore::Result::Ok &&
              !store.verify_token(companion_secret).has_value() && store.verify_token(token).has_value());

    {
        UserStore reloaded;
        reloaded.set_path(file);
        check("a store loaded from the file", reloaded.load() && reloaded.auth_required());
        check("...does not know the service token", !reloaded.verify_token(token).has_value());
        check("...nor lists one", reloaded.api_tokens().empty());
    }

    std::error_code ec;
    fs::remove_all(dir, ec);
    if (failures) std::printf("\n%d check(s) failed\n", failures);
    else          std::printf("\nAll checks passed\n");
    return failures ? 1 : 0;
}
