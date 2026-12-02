// ============================================================================
// liveplay/core/server_config.hpp
// ----------------------------------------------------------------------------
// The machine's own settings: what port to bind, how wide the master bus is,
// where the filesystem API may reach, which origins may call in. S3 gave these
// a file — liveplay.json beside the executable — fed by a precedence chain:
//
//     built-in default  <  liveplay.json  <  environment  <  command line
//
// P3 gives them a settings page, which means this file gains a WRITER. That is
// a reversal of something S3 said out loud ("the server never writes it"), so
// it is worth stating why it is not a contradiction.
//
// S3's reasoning was about SPARSENESS: an absent key means "not set", not "the
// default", which is what lets an installation keep taking improved defaults
// instead of freezing whatever they were the day the file appeared. A server
// that serialised its whole configuration would destroy that — every default
// would become a decision nobody made, permanently.
//
// So the writer here only ever touches keys somebody explicitly named. A patch
// of {"corsOrigin": "..."} writes exactly one key and leaves the file otherwise
// as it found it. Sparseness holds, improved defaults still arrive, and the
// difference between "an operator chose this" and "this is what the default was
// in September" is still legible in the file.
//
// ---------------------------------------------------------------------------
// One schema, four consumers
// ---------------------------------------------------------------------------
// The list in schema() is read by the file validator, by `--help`, by
// GET /api/server/config (which renders the form) and by PATCH (which validates
// it). Four consumers, one list — so a key cannot be readable and
// undocumented, or documented and rejected, or editable in the UI and quietly
// dropped on the way in. That was already half true when only the first two
// existed; adding an API is what makes it load-bearing.
//
// ---------------------------------------------------------------------------
// The lock, and why it exists
// ---------------------------------------------------------------------------
// Two of these values are security policy: fsRoots confines the filesystem API,
// corsOrigin decides which web origins may drive the server. Making them
// editable over the network moves them from "needs a shell on the machine" to
// "needs an administrator's token" — a real change in the threat model, since
// an admin who could widen fsRoots to the drive root could then read any file
// on the machine through the filesystem API.
//
// That is defensible: an administrator owns the Server tier by definition, and
// this is that tier. But the ownership model's rule R3 says server policy must
// be LOCKABLE, and this is what it was for. `--lock-server-config` (or
// LIVEPLAY_LOCK_SERVER_CONFIG, or the key in the file) makes every write here
// refuse with 403 and the settings page render read-only, saying why.
//
// The lock is deliberately NOT writable through patch(). A lock an
// administrator can turn off over the network is not a lock; a venue that sets
// it means it, and turning it off is a decision to be made at the machine. It
// is also, on purpose, off by default — the same posture S1, S2, S3 and U3 all
// took: the knob appears, the behaviour does not change until someone asks.
//
// ---------------------------------------------------------------------------
// Structured settings, applied live (OSC, D-20)
// ---------------------------------------------------------------------------
// One key is an object rather than a value: `osc`, the OSC interface's
// settings (docs/osc/OSC_DEV_GUIDE.md §7). Its members are described by the
// same kind of Field, so the one list still feeds all four consumers, ranges
// included. Three rules carry over from the flat keys, one level down:
//
//   * Sparse. Only the members somebody named are stored; the rest take the
//     built-in default (effective()). A PATCH merges member by member, and a
//     null member goes back to its default.
//   * Dropped one by one. A bad member is refused and named in `dropped`
//     ("osc.port (= 0 is outside the supported range [1, 65535])"); the good
//     members of the same patch land. A list (osc.allow, osc.destinations) is
//     replaced whole and refused whole: storing the list minus a bad entry
//     would delete the entry an administrator was editing.
//   * Locked by the same lock.
//
// It is the one key that applies without a restart: adding an iPad mid-show
// must not restart the audio server. The control server hands the new object
// to the service plugin of the same id (plugins/registry.hpp).
// ============================================================================
#pragma once

#include <nlohmann/json.hpp>

#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace liveplay::core {

using json = nlohmann::json;

// Bumped when the file's shape changes in a way an older server would read
// wrongly. Owned here because the file is owned here.
inline constexpr int kConfigSchemaVersion = 1;

class ServerConfig {
public:
    // Which tier supplied the value actually in force. The settings page needs
    // this or it lies: the desktop app always launches the server with --port,
    // so a port field that wrote the file and said nothing would appear to work
    // and change nothing.
    enum class Source { Default, File, Env, Cli };
    static std::string_view to_string(Source s);

    // When a change takes effect. The engine cannot be re-initialised while it
    // is running, so most of these are Restart and the page has to say so
    // rather than let an operator believe a sample-rate change took hold
    // mid-show.
    enum class Applies { Restart, Live };

    enum class Kind {
        Int, Real, Text, Bool, PathList,
        // A structured setting and its members (see the header comment):
        Object,       // members, each optional; a PATCH merges them
        List,         // an array of objects with `members`, min..max entries; replaced whole
        Choice,       // one of the words in `choices`
        IpAddress,    // an IPv4 or IPv6 address, or "" for the server's own --bind address
        Cidr,         // an IPv4 or IPv6 network, "192.168.1.0/24"; a lone address is that address
        Host,         // an IPv4 or IPv6 address, or a DNS name
        OscPatterns,  // OSC address patterns, min..max of them
    };
    static std::string_view kind_name(Kind k);   // as GET /api/server/config spells it

    // Every member an entry may leave out has a default initializer, so
    // GCC's -Wmissing-field-initializers (on with -Wextra) stays quiet.
    struct Field {
        std::string_view key;
        std::string_view flag{};    // the equivalent command-line flag
        Kind             kind;
        // Int, Real: the range. List, OscPatterns: how many entries. Text: a
        // member's most characters (0 for the flat keys: no limit but sanity).
        double           min     = 0;
        double           max     = 0;
        Applies          applies = Applies::Restart;
        std::string_view help{};
        // True for the two values that are security policy rather than
        // preference. The page marks them; the lock exists for them.
        bool             policy  = false;

        // Structured settings only.
        const std::vector<Field>* members = nullptr;   // Object, List: the members (of each entry)
        // A member's built-in default, as JSON text. Empty: the member is
        // required, which only a List entry's member may be.
        std::string_view fallback{};
        std::string_view choices{};   // Choice: the words, separated by '|'
        bool             unique = false;   // a List entry's member no two entries may share (ignoring case)
    };

    static const std::vector<Field>& schema();
    static const Field*              find(std::string_view key);

    void                  set_path(std::filesystem::path p);
    std::filesystem::path path() const;

    // Off by default. Set from --lock-server-config, the environment, or the
    // file — never from patch(), which is the whole point.
    void set_locked(bool locked);
    bool locked() const;

    // The file as it stands, or an empty object when there is none. A file that
    // cannot be parsed reads as empty here and is reported by the boot-time
    // reader; this accessor is for showing an operator what is stored, not for
    // deciding what is in force.
    json read() const;

    enum class Result { Ok, Locked, NotAnObject, IoError };
    static std::string_view describe(Result r);

    // Validate, merge, write. Only the keys named are touched. A key that fails
    // validation is dropped with a reason rather than failing the whole patch —
    // the same rule the project settings registry keeps, and for the same
    // reason: a client one version ahead should not have an entire form
    // rejected over one field this server has not heard of.
    //
    // A null value REMOVES a key, which is how "stop pinning this, go back to
    // the built-in default" is said.
    //
    // An object key (osc) is merged member by member, and a member that fails
    // is dropped and named with its path. `written` lists the keys the file
    // now holds a new value for, or no longer holds.
    Result patch(const json& p, json* out_file,
                 std::vector<std::string>* dropped = nullptr,
                 std::vector<std::string>* written = nullptr);

    // One value against the schema. nullopt drops it, with `why` explaining.
    //
    // For an object key the answer is the object's valid members (nullopt
    // only when `v` is not an object); each member it leaves out is named in
    // `dropped` with its path and reason. A null member is skipped: unset.
    // Values come back normalised: a CIDR as its network ("10.0.0.20" ->
    // "10.0.0.20/32"), an IPv6 address in its RFC 5952 form.
    static std::optional<json> validate(std::string_view key, const json& v,
                                        std::string& why,
                                        std::vector<std::string>* dropped = nullptr);

    // An object key's settings in force: every member, the stored one where
    // it is valid and the built-in default otherwise, list entries filled in
    // the same way. `stored` is the key's value in the file (null if absent).
    // For any other key, `stored` itself.
    static json effective(std::string_view key, const json& stored);

    // A field's members for GET /api/server/config, so the page validates as
    // the server does: key, type, help, range, default or "required",
    // choices, unique, and members of their own. [] for a flat key.
    static json describe_members(const Field& f);

private:
    bool write_locked(const json& doc) const;

    mutable std::mutex    mutex_;
    std::filesystem::path path_;
    bool                  locked_ = false;
};

} // namespace liveplay::core
