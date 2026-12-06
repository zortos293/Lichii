// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "lichii/channel/players.h"

namespace {
struct FakePlayer {
    bool connected;
    std::string profile;
};

std::array<FakePlayer, 10> MakePlayers() {
    return {{{true, "pro"},
             {true, "dualsense"},
             {false, "xbox"},
             {true, "joycon"},
             {false, ""},
             {false, ""},
             {false, ""},
             {false, ""},
             {false, "handheld"},
             {false, "other"}}};
}
} // namespace

TEST_CASE("Swapping players moves the whole record", "[channel][players]") {
    auto players = MakePlayers();
    REQUIRE(Channel::Players::Swap(players, 0, 3));
    REQUIRE(players[0].profile == "joycon");
    REQUIRE(players[3].profile == "pro");
    REQUIRE(players[0].connected);
    REQUIRE(players[3].connected);
    // Swapping into an empty slot moves the connection with it.
    REQUIRE(Channel::Players::Swap(players, 1, 2));
    REQUIRE_FALSE(players[1].connected);
    REQUIRE(players[2].connected);
    REQUIRE(players[2].profile == "dualsense");
}

TEST_CASE("Swaps stay within the eight players", "[channel][players]") {
    auto players = MakePlayers();
    REQUIRE_FALSE(Channel::Players::Swap(players, 0, 8)); // handheld is not a player slot
    REQUIRE_FALSE(Channel::Players::Swap(players, -1, 2));
    REQUIRE_FALSE(Channel::Players::Swap(players, 2, 2));
    REQUIRE(players[8].profile == "handheld");
    REQUIRE(Channel::Players::Shift(players, 0, -1) == 0); // already first
    REQUIRE(Channel::Players::Shift(players, 0, +1) == 1);
    REQUIRE(players[1].profile == "pro");
    REQUIRE(Channel::Players::Shift(players, 7, +1) == 7); // already last
}

TEST_CASE("Bindings compare by value", "[channel][players]") {
    using Channel::Players::CanonicalBinding;
    // An unmapped binding as MapPad leaves it and as Settings saves it.
    REQUIRE(CanonicalBinding("") == CanonicalBinding("[empty]"));
    REQUIRE(CanonicalBinding("[empty]").empty());
    // The same parameters saved in another order.
    REQUIRE(CanonicalBinding("engine:sdl,guid:abc,port:0,button:1") ==
            CanonicalBinding("button:1,port:0,guid:abc,engine:sdl"));
    // A changed value, or a binding against none, stays different.
    REQUIRE(CanonicalBinding("engine:sdl,guid:abc,port:0,button:1") !=
            CanonicalBinding("engine:sdl,guid:abc,port:0,button:2"));
    REQUIRE(CanonicalBinding("engine:sdl,guid:abc,port:0,motion:0") != CanonicalBinding(""));
}

TEST_CASE("A controller acts for the first connected record that maps it", "[channel][players]") {
    auto players = MakePlayers();
    const auto maps = [](const std::string& profile) {
        return [profile](const FakePlayer& player) { return player.profile == profile; };
    };
    REQUIRE(Channel::Players::OwnerOf(players, maps("joycon")) == 3);
    // Disconnected records keep their mapping but own nothing.
    REQUIRE(Channel::Players::OwnerOf(players, maps("xbox")) == -1);
    REQUIRE(Channel::Players::OwnerOf(players, maps("handheld")) == -1);
    // The handheld is player 1, ahead of players 2 to 8.
    players[8].connected = true;
    players[3].profile = "handheld";
    REQUIRE(Channel::Players::OwnerOf(players, maps("handheld")) == 0);
    // Mapped to two players, it acts for the first.
    players[3].profile = "dualsense";
    REQUIRE(Channel::Players::OwnerOf(players, maps("dualsense")) == 1);
    // The "other" record is no player.
    players[9].connected = true;
    REQUIRE(Channel::Players::OwnerOf(players, maps("other")) == -1);
}

TEST_CASE("Any binding names the controllers a record reads", "[channel][players]") {
    using Channel::Players::HasParam;
    using Channel::Players::UsesController;
    REQUIRE(HasParam("engine:sdl,port:0,guid:abc,button:1", "guid", "abc"));
    REQUIRE(HasParam("engine:sdl,port:0,guid:abc,button:1", "button", "1"));
    REQUIRE_FALSE(HasParam("engine:sdl,port:0,guid:abcd,button:1", "guid", "abc"));
    REQUIRE_FALSE(HasParam("engine:sdl,port:10,guid:abc", "port", "1"));
    REQUIRE_FALSE(HasParam("", "engine", "sdl"));

    struct Record {
        std::array<std::string, 3> buttons;
        std::array<std::string, 2> analogs;
        std::array<std::string, 1> motions;
    };
    // Player 1 on a Joy-Con pair: A on the right Joy-Con, the left stick on the left one.
    const Record pair{{"engine:sdl,port:0,guid:right,button:1", "", "[empty]"},
                      {"engine:sdl,port:0,guid:left,axis_x:0,axis_y:1", ""},
                      {"engine:keyboard,code:65"}};
    REQUIRE(UsesController(pair, "right", "", "0"));
    REQUIRE(UsesController(pair, "left", "", "0"));
    REQUIRE(UsesController(pair, "right", "left", "0")); // the pair as one device
    REQUIRE_FALSE(UsesController(pair, "left", "", "1")); // another pair's left Joy-Con
    // Keys with motion from a pad: the pad counts.
    const Record motion{{"engine:keyboard,code:67", "", ""},
                        {"", ""},
                        {"engine:sdl,motion:0,port:0,guid:pad"}};
    REQUIRE(UsesController(motion, "pad", "", "0"));
    REQUIRE_FALSE(UsesController(motion, "other", "", "0"));
}

TEST_CASE("Records that read the same controller through any binding share it",
          "[channel][players]") {
    using Channel::Players::ParamValue;
    REQUIRE(ParamValue("engine:sdl,port:0,guid:abc,button:1", "guid") == "abc");
    REQUIRE(ParamValue("engine:sdl,port:10,guid:abc", "port") == "10");
    REQUIRE(ParamValue("engine:sdl,portx:1,port:2", "port") == "2");
    REQUIRE(ParamValue("engine:sdl,button:1", "guid").empty());
    REQUIRE(ParamValue("", "guid").empty());

    struct Record {
        std::array<std::string, 3> buttons;
        std::array<std::string, 2> analogs;
        std::array<std::string, 1> motions;
    };
    // A on the keyboard, B and the left stick on pad X.
    Record mixed{{"engine:keyboard,code:65", "engine:sdl,port:0,guid:x,button:0", ""},
                 {"engine:sdl,port:0,guid:x,axis_x:0,axis_y:1", "engine:keyboard,code:66"},
                 {""}};
    // Nothing on A, the stick on pad X.
    const Record no_a{{"", "", "[empty]"}, {"engine:sdl,port:0,guid:x,axis_x:0,axis_y:1", ""}, {""}};
    const Record pad_x{{"engine:sdl,port:0,guid:x,button:1", "", ""}, {"", ""}, {""}};
    const Record pad_x_port1{{"engine:sdl,port:1,guid:x,button:1", "", ""}, {"", ""}, {""}};
    const Record keys{{"engine:keyboard,code:65", "", ""}, {"", ""}, {""}};

    REQUIRE(Channel::Players::HasBindings(no_a));
    REQUIRE(Channel::Players::HasBindings(keys));
    REQUIRE_FALSE(
        Channel::Players::HasBindings(Record{{"", "[empty]", ""}, {"", "[empty]"}, {""}}));

    using Channel::Players::OnKeyboard;
    REQUIRE(OnKeyboard(keys, 0));
    REQUIRE(OnKeyboard(mixed, 0)); // A on a key
    REQUIRE_FALSE(OnKeyboard(pad_x, 0));
    REQUIRE_FALSE(OnKeyboard(no_a, 0)); // nothing on a key
    // A unbound, B on a custom key: still the keyboard, so its keys are kept.
    REQUIRE(OnKeyboard(Record{{"[empty]", "engine:keyboard,code:90", ""}, {"", ""}, {""}}, 0));
    // A on a pad, B on a key: the pad's.
    REQUIRE_FALSE(OnKeyboard(
        Record{{"engine:sdl,port:0,guid:x,button:1", "engine:keyboard,code:90", ""}, {"", ""}, {""}},
        0));

    REQUIRE(Channel::Players::ReadsController(mixed));
    REQUIRE(Channel::Players::ReadsController(no_a));
    REQUIRE_FALSE(Channel::Players::ReadsController(keys));

    REQUIRE(Channel::Players::SharesController(no_a, pad_x));
    REQUIRE(Channel::Players::SharesController(pad_x, mixed));
    REQUIRE_FALSE(Channel::Players::SharesController(pad_x, pad_x_port1)); // same model, another pad
    REQUIRE_FALSE(Channel::Players::SharesController(keys, mixed)); // the keyboard isn't held
    REQUIRE_FALSE(Channel::Players::SharesController(pad_x, keys));

    // The keys stay; only what reads the other player's pad is replaced.
    using Channel::Players::BindingKind;
    // Keys 100 up for buttons, 200 up for sticks, 300 up for motion.
    const auto default_key = [](BindingKind kind, std::size_t index) {
        const std::size_t base = kind == BindingKind::Button   ? 100
                                 : kind == BindingKind::Analog ? 200
                                                               : 300;
        return "engine:keyboard,code:" + std::to_string(base + index);
    };
    Channel::Players::ReplaceShared(mixed, pad_x, default_key);
    REQUIRE(mixed.buttons[0] == "engine:keyboard,code:65");
    REQUIRE(mixed.buttons[1] == "engine:keyboard,code:101");
    REQUIRE(mixed.buttons[2].empty()); // unbound before, so left unbound
    REQUIRE(mixed.analogs[0] == "engine:keyboard,code:200");
    REQUIRE(mixed.analogs[1] == "engine:keyboard,code:66");
    REQUIRE(mixed.motions[0].empty());
    REQUIRE_FALSE(Channel::Players::SharesController(mixed, pad_x));

    // A on the held pad, B on a custom key, motion from another pad: only A changes.
    Record pad_a{{"engine:sdl,port:0,guid:x,button:0", "engine:keyboard,code:90", ""},
                 {"", ""},
                 {"engine:sdl,port:0,guid:y,motion:0"}};
    Channel::Players::ReplaceShared(pad_a, pad_x, default_key);
    REQUIRE(pad_a.buttons[0] == "engine:keyboard,code:100");
    REQUIRE(pad_a.buttons[1] == "engine:keyboard,code:90");
    REQUIRE(pad_a.motions[0] == "engine:sdl,port:0,guid:y,motion:0");
    REQUIRE(OnKeyboard(pad_a, 0));

    // A stick made from buttons with a direction on the held pad: the stick takes default keys.
    // One made from keys alone stays.
    const std::string pad_stick =
        "engine:analog_from_button,up:engine$0sdl$1port$00$1guid$0x$1button$011,"
        "down:engine$0keyboard$1code$083,modifier:engine$0keyboard$1code$016,modifier_scale:0.5";
    const std::string key_stick = "engine:analog_from_button,up:engine$0keyboard$1code$087,"
                                  "down:engine$0keyboard$1code$083,modifier_scale:0.5";
    Record sticks{{"engine:keyboard,code:65", "", ""}, {pad_stick, key_stick}, {""}};
    REQUIRE(Channel::Players::UsesController(sticks, "x", "", "0"));
    REQUIRE_FALSE(Channel::Players::UsesController(sticks, "x", "", "1"));
    REQUIRE(Channel::Players::ReadsController(sticks));
    REQUIRE(Channel::Players::SharesController(sticks, pad_x));
    Channel::Players::ReplaceShared(sticks, pad_x, default_key);
    REQUIRE(sticks.analogs[0] == "engine:keyboard,code:200");
    REQUIRE(sticks.analogs[1] == key_stick);
    REQUIRE_FALSE(Channel::Players::SharesController(sticks, pad_x));
    REQUIRE(Channel::Players::Unescape("a$0b$1c$2d$3") == "a:b,c$d$3");

    // Up on the held pad, down and the modifier on custom keys: only up takes the default key,
    // and the stick's own settings stay.
    const auto key_sticks = [](BindingKind kind, std::size_t index) -> std::string {
        if (kind != BindingKind::Analog) {
            return "engine:keyboard,code:" + std::to_string(100 + index);
        }
        return "engine:analog_from_button,up:engine$0keyboard$1code$0300,"
               "down:engine$0keyboard$1code$0301,left:engine$0keyboard$1code$0302,"
               "right:engine$0keyboard$1code$0303,modifier:engine$0keyboard$1code$0304,"
               "modifier_scale:0.5";
    };
    Record mixed_stick{{"", "", ""}, {pad_stick, ""}, {""}};
    Channel::Players::ReplaceShared(mixed_stick, pad_x, key_sticks);
    REQUIRE(mixed_stick.analogs[0] ==
            "engine:analog_from_button,up:engine$0keyboard$1code$0300,"
            "down:engine$0keyboard$1code$083,modifier:engine$0keyboard$1code$016,"
            "modifier_scale:0.5");
    REQUIRE_FALSE(Channel::Players::SharesController(mixed_stick, pad_x));
    REQUIRE(Channel::Players::WithParam("engine:x,a:1", "b", "2") == "engine:x,a:1,b:2");
    REQUIRE(Channel::Players::WithParam("engine:x,a:1,b:3", "a", "2") == "engine:x,a:2,b:3");
    REQUIRE(Channel::Players::WithParam("engine:x,a:1,b:3", "a", "") == "engine:x,b:3");
    REQUIRE(Channel::Players::WithParam("engine:x,ab:1", "a", "2") == "engine:x,ab:1,a:2");

    // Cleared instead, nothing reads the pad any more.
    Record cleared{{"engine:sdl,port:0,guid:x,button:0", "", ""}, {"", ""}, {""}};
    Channel::Players::ReplaceShared(cleared, pad_x,
                                    [](BindingKind, std::size_t) { return std::string{}; });
    REQUIRE_FALSE(Channel::Players::HasBindings(cleared));
}

TEST_CASE("Disconnect and first free slot", "[channel][players]") {
    auto players = MakePlayers();
    REQUIRE(Channel::Players::FirstFreeSlot(players) == 2);
    REQUIRE(Channel::Players::Disconnect(players, 1));
    REQUIRE_FALSE(Channel::Players::Disconnect(players, 1)); // already off
    REQUIRE(Channel::Players::FirstFreeSlot(players) == 1);
    for (auto& p : players) {
        p.connected = true;
    }
    REQUIRE(Channel::Players::FirstFreeSlot(players) == -1);
}
