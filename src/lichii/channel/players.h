// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Player slot rules of the Controllers page, over any array of player records with a
// `connected` flag (Settings::PlayerInput in the app, a small struct in tests).
namespace Channel::Players {

inline constexpr int MaxPlayers = 8;
// The handheld's record in Settings::values.players. While player 1 plays on the handheld,
// Settings > Controls keeps player 1 disconnected and the handheld connected.
inline constexpr std::size_t HandheldIndex = 8;

// Swaps two players' whole records (profile, mapping, controller type and connection), which
// moves a controller to another player number. Returns false and changes nothing for a bad index.
template <typename Player, std::size_t N>
constexpr bool Swap(std::array<Player, N>& players, int a, int b) {
    const int limit = std::min<int>(MaxPlayers, static_cast<int>(N));
    if (a < 0 || b < 0 || a >= limit || b >= limit || a == b) {
        return false;
    }
    std::swap(players[static_cast<std::size_t>(a)], players[static_cast<std::size_t>(b)]);
    return true;
}

// Moves player `from` one step left (-1) or right (+1); the neighbour takes its place.
template <typename Player, std::size_t N>
constexpr int Shift(std::array<Player, N>& players, int from, int direction) {
    const int to = from + (direction < 0 ? -1 : 1);
    return Swap(players, from, to) ? to : from;
}

// Disconnects a player. Player 1 may be disconnected too; the game then sees no controller until
// one is connected again.
template <typename Player, std::size_t N>
constexpr bool Disconnect(std::array<Player, N>& players, int index) {
    if (index < 0 || index >= std::min<int>(MaxPlayers, static_cast<int>(N)) ||
        !players[static_cast<std::size_t>(index)].connected) {
        return false;
    }
    players[static_cast<std::size_t>(index)].connected = false;
    return true;
}

// The first player slot without a controller, where a newly seen controller is offered; -1 if
// all eight are taken.
template <typename Player, std::size_t N>
constexpr int FirstFreeSlot(const std::array<Player, N>& players) {
    const int limit = std::min<int>(MaxPlayers, static_cast<int>(N));
    for (int i = 0; i < limit; ++i) {
        if (!players[static_cast<std::size_t>(i)].connected) {
            return i;
        }
    }
    return -1;
}

// The player that a controller several records may map acts for: the first connected record that
// maps it owns it, in the order player 1, the handheld (player 1 too, so 0), then players 2 to 8.
// -1 when no connected record maps it. `maps` says whether a record maps the controller.
template <typename Player, std::size_t N, typename Maps>
constexpr int OwnerOf(const std::array<Player, N>& players, const Maps& maps) {
    const auto owns = [&](std::size_t index) {
        return index < N && players[index].connected && maps(players[index]);
    };
    if (owns(0) || owns(HandheldIndex)) {
        return 0;
    }
    const int limit = std::min<int>(MaxPlayers, static_cast<int>(N));
    for (int i = 1; i < limit; ++i) {
        if (owns(static_cast<std::size_t>(i))) {
            return i;
        }
    }
    return -1;
}

// Whether a serialized binding ("engine:sdl,port:0,guid:abc,button:1") holds `key` with exactly
// `value`.
constexpr bool HasParam(std::string_view binding, std::string_view key, std::string_view value) {
    std::size_t start = 0;
    while (start <= binding.size()) {
        const std::size_t end = std::min(binding.find(',', start), binding.size());
        const std::string_view part = binding.substr(start, end - start);
        if (part.size() == key.size() + 1 + value.size() && part.substr(0, key.size()) == key &&
            part[key.size()] == ':' && part.substr(key.size() + 1) == value) {
            return true;
        }
        start = end + 1;
    }
    return false;
}

// The value of `key` in a serialized binding, or an empty view when it has none.
constexpr std::string_view ParamValue(std::string_view binding, std::string_view key) {
    std::size_t start = 0;
    while (start <= binding.size()) {
        const std::size_t end = std::min(binding.find(',', start), binding.size());
        const std::string_view part = binding.substr(start, end - start);
        if (part.size() > key.size() && part.substr(0, key.size()) == key &&
            part[key.size()] == ':') {
            return part.substr(key.size() + 1);
        }
        start = end + 1;
    }
    return {};
}

// Whether a serialized binding reads a game controller, through SDL or the Joy-Con driver.
constexpr bool IsPadBinding(std::string_view binding) {
    return HasParam(binding, "engine", "sdl") || HasParam(binding, "engine", "joycon");
}

// A binding nested in another as a parameter value, with ParamPackage's escapes undone: "$0" is
// ':', "$1" is ',' and "$2" is '$'.
inline std::string Unescape(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char next = i + 1 < value.size() ? value[i + 1] : '\0';
        if (value[i] == '$' && next >= '0' && next <= '2') {
            out += next == '0' ? ':' : next == '1' ? ',' : '$';
            ++i;
        } else {
            out += value[i];
        }
    }
    return out;
}

// Whether `reads` holds for a binding or, for a stick made from buttons ("analog_from_button", as
// Settings > Controls maps a stick to buttons), for any of its directions or its modifier.
template <typename Reads>
bool AnyInput(std::string_view binding, const Reads& reads) {
    if (!HasParam(binding, "engine", "analog_from_button")) {
        return reads(binding);
    }
    constexpr std::array<std::string_view, 5> parts{"up", "down", "left", "right", "modifier"};
    return std::any_of(parts.begin(), parts.end(), [&](std::string_view part) {
        const std::string input = Unescape(ParamValue(binding, part));
        return reads(std::string_view{input});
    });
}

// Whether any binding of a player record (buttons, sticks, motion) reads the game controller with
// this guid and port through SDL or the Joy-Con driver. Either Joy-Con of a pair counts: the
// drivers list a pair as one device with the second Joy-Con's guid as `guid2`, on the same port,
// besides each Joy-Con on its own.
template <typename Player>
bool UsesController(const Player& player, std::string_view guid, std::string_view guid2,
                    std::string_view port) {
    const auto uses = [&](const std::string& binding) {
        return AnyInput(binding, [&](std::string_view input) {
            return IsPadBinding(input) && HasParam(input, "port", port) &&
                   (HasParam(input, "guid", guid) ||
                    (!guid2.empty() && HasParam(input, "guid", guid2)));
        });
    };
    return std::any_of(player.buttons.begin(), player.buttons.end(), uses) ||
           std::any_of(player.analogs.begin(), player.analogs.end(), uses) ||
           std::any_of(player.motions.begin(), player.motions.end(), uses);
}

// Whether any binding of a player record reads a game controller.
template <typename Player>
bool ReadsController(const Player& player) {
    const auto pad = [](const std::string& binding) { return AnyInput(binding, IsPadBinding); };
    return std::any_of(player.buttons.begin(), player.buttons.end(), pad) ||
           std::any_of(player.analogs.begin(), player.analogs.end(), pad) ||
           std::any_of(player.motions.begin(), player.motions.end(), pad);
}

// Whether a player record binds anything at all (buttons, sticks, motion). Settings writes an
// empty binding as "" or "[empty]".
template <typename Player>
bool HasBindings(const Player& player) {
    const auto bound = [](const std::string& binding) {
        return !binding.empty() && binding != "[empty]";
    };
    return std::any_of(player.buttons.begin(), player.buttons.end(), bound) ||
           std::any_of(player.analogs.begin(), player.analogs.end(), bound) ||
           std::any_of(player.motions.begin(), player.motions.end(), bound);
}

// Whether a player record plays on the keyboard: A on a key, or A unbound and another button on a
// key. `a` is A's index in `buttons`.
template <typename Player>
bool OnKeyboard(const Player& player, std::size_t a) {
    const auto key = [](const std::string& binding) {
        return HasParam(binding, "engine", "keyboard");
    };
    const std::string& a_binding = player.buttons[a];
    if (key(a_binding)) {
        return true;
    }
    return (a_binding.empty() || a_binding == "[empty]") &&
           std::any_of(player.buttons.begin(), player.buttons.end(), key);
}

// Whether a binding reads a game controller (itself, or a direction of a stick made from buttons)
// that a binding of `other` reads too.
template <typename Player>
bool ReadsSharedPad(std::string_view binding, const Player& other) {
    return AnyInput(binding, [&other](std::string_view input) {
        return IsPadBinding(input) &&
               UsesController(other, ParamValue(input, "guid"), {}, ParamValue(input, "port"));
    });
}

// Whether a binding of `player` reads a game controller that a binding of `other` reads too.
template <typename Player>
bool SharesController(const Player& player, const Player& other) {
    const auto shared = [&other](const std::string& binding) {
        return ReadsSharedPad(binding, other);
    };
    return std::any_of(player.buttons.begin(), player.buttons.end(), shared) ||
           std::any_of(player.analogs.begin(), player.analogs.end(), shared) ||
           std::any_of(player.motions.begin(), player.motions.end(), shared);
}

// Which list of a player record a binding is in.
enum class BindingKind { Button, Analog, Motion };

// A serialized binding with `key` set to `value` (an escaped nested binding, say): replaced in
// place, or added at the end. An empty `value` takes the key out.
inline std::string WithParam(std::string_view binding, std::string_view key,
                             std::string_view value) {
    std::string out;
    bool found = false;
    const auto add = [&out](std::string_view text) {
        out.append(out.empty() ? "" : ",").append(text);
    };
    std::size_t start = 0;
    while (start <= binding.size()) {
        const std::size_t end = std::min(binding.find(',', start), binding.size());
        const std::string_view part = binding.substr(start, end - start);
        start = end + 1;
        if (part.size() <= key.size() || part.substr(0, key.size()) != key ||
            part[key.size()] != ':') {
            add(part);
        } else if (!found && !value.empty()) {
            add(std::string(key) + ':' + std::string(value));
            found = true;
        }
    }
    if (!found && !value.empty()) {
        add(std::string(key) + ':' + std::string(value));
    }
    return out;
}

// A stick made from buttons with each direction and modifier that reads a controller `other`
// reads taken from `keys` (a stick made from keys); its other parts and settings stay.
template <typename Player>
std::string WithoutSharedParts(std::string_view stick, std::string_view keys,
                               const Player& other) {
    std::string out(stick);
    for (const std::string_view part : {"up", "down", "left", "right", "modifier"}) {
        if (ReadsSharedPad(Unescape(ParamValue(out, part)), other)) {
            out = WithParam(out, part, ParamValue(keys, part));
        }
    }
    return out;
}

// Replaces every binding of `player` that reads a game controller a binding of `other` reads too
// with `make(kind, index)`; of a stick made from buttons, only the shared directions and modifier.
// The player's other bindings (keys, or a controller `other` doesn't read) stay as they are.
template <typename Player, typename Make>
void ReplaceShared(Player& player, const Player& other, const Make& make) {
    const auto replace = [&](auto& bindings, BindingKind kind) {
        for (std::size_t i = 0; i < bindings.size(); ++i) {
            auto& binding = bindings[i];
            if (!ReadsSharedPad(binding, other)) {
                continue;
            }
            auto keys = make(kind, i);
            // A stick made from buttons keeps the parts no one else reads.
            if (HasParam(binding, "engine", "analog_from_button") &&
                HasParam(keys, "engine", "analog_from_button")) {
                binding = WithoutSharedParts(binding, keys, other);
            } else {
                binding = std::move(keys);
            }
        }
    };
    replace(player.buttons, BindingKind::Button);
    replace(player.analogs, BindingKind::Analog);
    replace(player.motions, BindingKind::Motion);
}

// A binding (a serialized parameter list such as "engine:sdl,port:0,button:1") as a value, so
// two that mean the same compare equal: empty however it is written ("" or "[empty]"), and its
// parameters in one order whatever order they were saved in. Escaped separators stay escaped.
inline std::string CanonicalBinding(std::string_view binding) {
    if (binding.empty() || binding == "[empty]") {
        return {};
    }
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (start <= binding.size()) {
        const std::size_t end = std::min(binding.find(',', start), binding.size());
        parts.push_back(binding.substr(start, end - start));
        start = end + 1;
    }
    std::sort(parts.begin(), parts.end());
    std::string result;
    for (const auto part : parts) {
        if (!result.empty()) {
            result += ',';
        }
        result += part;
    }
    return result;
}

} // namespace Channel::Players
