#pragma once
// =============================================================================
// plugins/osc/space.hpp — what an OSC address names in the show, right now
// -----------------------------------------------------------------------------
// Cue numbers, the shortcut words (selected, next, current), carts and buses
// are resolved against the show as LivePlay holds it when the message runs
// (docs/osc/OSC_DEV_GUIDE.md §3.1):
//   * a cue number is what the operator reads on screen, dotted: each part
//     less the show's indexDisplayStart is the API's zero-based index path;
//   * next is the summary's Up Next; current is the cue Stop Current would
//     stop: the one fired last that is playing or fading in, else a paused
//     one;
//   * carts are page.cart as the wall shows them (1-based), or the raw slot;
//   * a bus number is the bus's saved number; master and preview are the
//     buses holding those roles.
// A pattern is matched against the concrete addresses this yields, so it
// follows the show: a cue added later is matched too.
//
// Until the state model (WP7) keeps the show in memory, each message that
// needs it reads it through the API, at most once per part per message
// (Show). Reads use the plugin's own credential: the client's was checked
// before anything ran, and an API token reaches all of these.
// =============================================================================
#include "address_map.hpp"

#include "liveplay/plugins/service.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace liveplay::plugins::osc {

// What one address names. A literal address carries only what it spelled; a
// target found in the show (by a pattern) also carries what it resolved to.
struct Target {
    std::vector<std::pair<std::string, std::string>> bound;   // "<cue>" → "2.35"
    std::string        label;      // "cue 2.35", "cart 2.5", "bus 3"; "" when the address names no target
    std::string        item_uuid;  // a cue, or the cue a cart plays
    std::optional<int> slot;       // a cart
    std::string        bus_id;     // a bus

    // The part a placeholder stood for; "" when it doesn't appear.
    std::string value(std::string_view placeholder) const;
};

// A literal address's target: its placeholders, and a label for messages.
Target literal_target(const AddressMap::Match& m);

struct CueInfo {
    std::string      uuid;
    std::vector<int> index;   // zero-based path
    std::string      type;
};
struct CartInfo {
    int         slot = 0;
    int         page = 0;       // zero-based, in strip order
    int         position = 0;   // zero-based
    std::string item_uuid;
    bool        tab = false;    // plays a whole playlist tab
};
struct BusInfo {
    std::string        id;
    std::optional<int> number;
    bool               master = false;
    bool               preview = false;
    int                order = 0;
    bool               mono_check = false;   // Preview only
};
struct PageInfo {
    int slot_base = 0;
    int size = 16;
};

class Show {
public:
    explicit Show(ApiClient& api) : api_(api) {}

    // Each is read once, on first use. nullptr (or nullopt), with `why` set,
    // when LivePlay didn't answer.
    const std::vector<CueInfo>*  cues(std::string& why);    // the playlist, in order
    std::optional<int>           display_start(std::string& why);
    const nlohmann::json*        summary(std::string& why);
    const std::vector<CartInfo>* carts(std::string& why);   // the bound carts, in wall order
    const std::vector<BusInfo>*  buses(std::string& why);   // in mixer order
    const std::vector<PageInfo>* pages(std::string& why);   // cart pages, in strip order

    // "2.35" → the zero-based path. nullopt, with `why`, for a number no cue
    // can have.
    std::optional<std::vector<int>> cue_index(std::string_view number, std::string& why);
    // A number or a shortcut word → the item's uuid.
    std::optional<std::string> cue_uuid(std::string_view spelled, std::string& why);
    // A target's cart slot, from whichever form spelled it.
    std::optional<int> cart_slot(const Target& t, std::string& why);
    // The cue a cart plays. `label` names the cart in `why`.
    std::optional<std::string> cart_item(int slot, std::string_view label, std::string& why);
    // A bus number, master or preview → the bus's id.
    std::optional<std::string> bus_id(std::string_view spelled, std::string& why);

    // Every concrete form `a` has in the show right now, with what each one
    // names, in playlist, cart-wall or mixer order. Only for the placeholders
    // command addresses use (cues, carts, buses); an address without
    // placeholders has one form, itself. nullopt, with `why`, when a read
    // failed or the address uses a placeholder this doesn't enumerate.
    std::optional<std::vector<std::pair<std::string, Target>>> concrete(const Address& a, std::string& why);

private:
    // One read's answer, or why there is none: either is kept for the message.
    struct Cached {
        bool                          tried = false;
        std::optional<nlohmann::json> body;
        std::string                   error;
    };
    const nlohmann::json* read(const char* path, const char* what, Cached& slot, std::string& why);
    std::string number_of(const std::vector<int>& index, int start) const;

    ApiClient& api_;
    Cached     summary_, header_, tabs_;
    std::optional<std::vector<CueInfo>>  cues_;
    std::optional<std::vector<CartInfo>> carts_;
    std::optional<std::vector<BusInfo>>  buses_;
    std::optional<std::vector<PageInfo>> pages_;
};

// The uuid Stop Current would stop, from a state summary's playing[]; "" if
// nothing is playing or paused.
std::string current_cue(const nlohmann::json& summary);

} // namespace liveplay::plugins::osc
