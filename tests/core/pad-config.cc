/***************************************************************************
 *   Copyright (C) 2026 PCSX-Redux authors                                 *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.           *
 ***************************************************************************/

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_scancode.h>

#include <memory>
#include <utility>

#include "core/pad.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "tests/test-system.h"

// The "pads" section of the config attached to issue #2094, written by a GLFW build.
static const char* c_glfwPads = R"json([
    {
        "Connected": true,
        "Controller_PadCircle": 1,
        "Controller_PadCross": 0,
        "Controller_PadDown": 13,
        "Controller_PadL1": 4,
        "Controller_PadL2": 15,
        "Controller_PadL3": 9,
        "Controller_PadLeft": 14,
        "Controller_PadR1": 5,
        "Controller_PadR2": 16,
        "Controller_PadR3": 10,
        "Controller_PadRight": 12,
        "Controller_PadSelect": 6,
        "Controller_PadSquare": 2,
        "Controller_PadSstart": 7,
        "Controller_PadTriangle": 3,
        "Controller_PadUp": 11,
        "DeviceType": 1,
        "ID": 0,
        "Keyboard_AnalogMode": 256,
        "Keyboard_PadCircle": 68,
        "Keyboard_PadCross": 88,
        "Keyboard_PadDown": 264,
        "Keyboard_PadL1": 81,
        "Keyboard_PadL2": 65,
        "Keyboard_PadL3": 87,
        "Keyboard_PadLeft": 263,
        "Keyboard_PadR1": 82,
        "Keyboard_PadR2": 70,
        "Keyboard_PadR3": 84,
        "Keyboard_PadRight": 262,
        "Keyboard_PadSelect": 92,
        "Keyboard_PadSquare": 90,
        "Keyboard_PadSstart": 257,
        "Keyboard_PadTriangle": 83,
        "Keyboard_PadUp": 265,
        "MouseSensitivityX": 0.5,
        "MouseSensitivityY": 0.5,
        "PadType": 2
    },
    {
        "Connected": false,
        "Controller_PadCircle": 1,
        "Controller_PadCross": 0,
        "Controller_PadDown": 13,
        "Controller_PadL1": 4,
        "Controller_PadL2": 15,
        "Controller_PadL3": 9,
        "Controller_PadLeft": 14,
        "Controller_PadR1": 5,
        "Controller_PadR2": 16,
        "Controller_PadR3": 10,
        "Controller_PadRight": 12,
        "Controller_PadSelect": 6,
        "Controller_PadSquare": 2,
        "Controller_PadSstart": 7,
        "Controller_PadTriangle": 3,
        "Controller_PadUp": 11,
        "DeviceType": 0,
        "ID": 0,
        "Keyboard_AnalogMode": -1,
        "Keyboard_PadCircle": 68,
        "Keyboard_PadCross": 88,
        "Keyboard_PadDown": 264,
        "Keyboard_PadL1": 81,
        "Keyboard_PadL2": 65,
        "Keyboard_PadL3": 87,
        "Keyboard_PadLeft": 263,
        "Keyboard_PadR1": 82,
        "Keyboard_PadR2": 70,
        "Keyboard_PadR3": 84,
        "Keyboard_PadRight": 262,
        "Keyboard_PadSelect": 259,
        "Keyboard_PadSquare": 90,
        "Keyboard_PadSstart": 257,
        "Keyboard_PadTriangle": 83,
        "Keyboard_PadUp": 265,
        "MouseSensitivityX": 0.5,
        "MouseSensitivityY": 0.5,
        "PadType": 1
    }
])json";

TEST(PadConfig, MigratesGlfwKeys) {
    auto pads = nlohmann::json::parse(c_glfwPads);
    auto& pad = pads[0];
    EXPECT_TRUE(PCSX::Pads::migrateKeyboardBindings(pad));
    EXPECT_EQ(pad["KeyboardBindingsVersion"], 1);
    EXPECT_EQ(pad["Keyboard_PadUp"], SDL_SCANCODE_UP);
    EXPECT_EQ(pad["Keyboard_PadRight"], SDL_SCANCODE_RIGHT);
    EXPECT_EQ(pad["Keyboard_PadDown"], SDL_SCANCODE_DOWN);
    EXPECT_EQ(pad["Keyboard_PadLeft"], SDL_SCANCODE_LEFT);
    EXPECT_EQ(pad["Keyboard_PadCross"], SDL_SCANCODE_X);
    EXPECT_EQ(pad["Keyboard_PadTriangle"], SDL_SCANCODE_S);
    EXPECT_EQ(pad["Keyboard_PadSquare"], SDL_SCANCODE_Z);
    EXPECT_EQ(pad["Keyboard_PadCircle"], SDL_SCANCODE_D);
    EXPECT_EQ(pad["Keyboard_PadSelect"], SDL_SCANCODE_BACKSLASH);
    EXPECT_EQ(pad["Keyboard_PadSstart"], SDL_SCANCODE_RETURN);
    EXPECT_EQ(pad["Keyboard_PadL1"], SDL_SCANCODE_Q);
    EXPECT_EQ(pad["Keyboard_PadL2"], SDL_SCANCODE_A);
    EXPECT_EQ(pad["Keyboard_PadL3"], SDL_SCANCODE_W);
    EXPECT_EQ(pad["Keyboard_PadR1"], SDL_SCANCODE_R);
    EXPECT_EQ(pad["Keyboard_PadR2"], SDL_SCANCODE_F);
    EXPECT_EQ(pad["Keyboard_PadR3"], SDL_SCANCODE_T);
    EXPECT_EQ(pad["Keyboard_AnalogMode"], SDL_SCANCODE_ESCAPE);
    EXPECT_EQ(pad["Controller_PadUp"], 11);

    auto& pad2 = pads[1];
    EXPECT_TRUE(PCSX::Pads::migrateKeyboardBindings(pad2));
    EXPECT_EQ(pad2["Keyboard_PadSelect"], SDL_SCANCODE_BACKSPACE);
    EXPECT_EQ(pad2["Keyboard_AnalogMode"], SDL_SCANCODE_UNKNOWN);

    EXPECT_FALSE(PCSX::Pads::migrateKeyboardBindings(pad));
    EXPECT_EQ(pad["Keyboard_PadUp"], SDL_SCANCODE_UP);
}

TEST(PadConfig, LeavesScancodesAlone) {
    // Unstamped config from an SDL build: default bindings, analog mode unbound.
    auto pads = nlohmann::json::parse(c_glfwPads);
    auto& pad = pads[0];
    PCSX::Pads::migrateKeyboardBindings(pad);
    pad.erase("KeyboardBindingsVersion");
    pad["Keyboard_AnalogMode"] = SDL_SCANCODE_UNKNOWN;
    auto before = pad;
    EXPECT_FALSE(PCSX::Pads::migrateKeyboardBindings(pad));
    pad.erase("KeyboardBindingsVersion");
    EXPECT_EQ(pad, before);

    // Stamped config: never touched, whatever the values look like.
    auto stamped = nlohmann::json::parse(c_glfwPads)[0];
    stamped["KeyboardBindingsVersion"] = 1;
    before = stamped;
    EXPECT_FALSE(PCSX::Pads::migrateKeyboardBindings(stamped));
    EXPECT_EQ(stamped, before);
}

static void expectSdlControllerDefaults(const nlohmann::json& pad) {
    EXPECT_EQ(pad["Controller_PadUp"], SDL_GAMEPAD_BUTTON_DPAD_UP);
    EXPECT_EQ(pad["Controller_PadRight"], SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
    EXPECT_EQ(pad["Controller_PadDown"], SDL_GAMEPAD_BUTTON_DPAD_DOWN);
    EXPECT_EQ(pad["Controller_PadLeft"], SDL_GAMEPAD_BUTTON_DPAD_LEFT);
    EXPECT_EQ(pad["Controller_PadCross"], SDL_GAMEPAD_BUTTON_SOUTH);
    EXPECT_EQ(pad["Controller_PadTriangle"], SDL_GAMEPAD_BUTTON_NORTH);
    EXPECT_EQ(pad["Controller_PadSquare"], SDL_GAMEPAD_BUTTON_WEST);
    EXPECT_EQ(pad["Controller_PadCircle"], SDL_GAMEPAD_BUTTON_EAST);
    EXPECT_EQ(pad["Controller_PadSelect"], SDL_GAMEPAD_BUTTON_BACK);
    EXPECT_EQ(pad["Controller_PadSstart"], SDL_GAMEPAD_BUTTON_START);
    EXPECT_EQ(pad["Controller_PadL1"], SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    EXPECT_EQ(pad["Controller_PadL2"], 100);
    EXPECT_EQ(pad["Controller_PadL3"], SDL_GAMEPAD_BUTTON_LEFT_STICK);
    EXPECT_EQ(pad["Controller_PadR1"], SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    EXPECT_EQ(pad["Controller_PadR2"], 101);
    EXPECT_EQ(pad["Controller_PadR3"], SDL_GAMEPAD_BUTTON_RIGHT_STICK);
}

TEST(PadConfig, MigratesGlfwButtons) {
    auto pads = nlohmann::json::parse(c_glfwPads);
    auto& pad = pads[0];
    EXPECT_TRUE(PCSX::Pads::migrateControllerBindings(pad));
    EXPECT_EQ(pad["ControllerBindingsVersion"], 1);
    expectSdlControllerDefaults(pad);
    EXPECT_EQ(pad["Keyboard_PadUp"], 265);

    EXPECT_FALSE(PCSX::Pads::migrateControllerBindings(pad));
    expectSdlControllerDefaults(pad);

    // Saved again by an SDL build after the keyboard migration: still GLFW buttons (issue #1278).
    auto resaved = nlohmann::json::parse(c_glfwPads)[0];
    PCSX::Pads::migrateKeyboardBindings(resaved);
    EXPECT_TRUE(PCSX::Pads::migrateControllerBindings(resaved));
    expectSdlControllerDefaults(resaved);

    auto unbound = nlohmann::json::parse(c_glfwPads)[0];
    unbound["Controller_PadR3"] = 17;
    EXPECT_TRUE(PCSX::Pads::migrateControllerBindings(unbound));
    EXPECT_EQ(unbound["Controller_PadR3"], SDL_GAMEPAD_BUTTON_INVALID);
}

TEST(PadConfig, LeavesSdlButtonsAlone) {
    // Unstamped config from an SDL build: default bindings.
    auto pad = nlohmann::json::parse(c_glfwPads)[0];
    PCSX::Pads::migrateControllerBindings(pad);
    pad.erase("ControllerBindingsVersion");
    auto before = pad;
    EXPECT_FALSE(PCSX::Pads::migrateControllerBindings(pad));
    pad.erase("ControllerBindingsVersion");
    EXPECT_EQ(pad, before);

    // Stamped config: never touched, whatever the values look like.
    auto stamped = nlohmann::json::parse(c_glfwPads)[0];
    stamped["ControllerBindingsVersion"] = 1;
    before = stamped;
    EXPECT_FALSE(PCSX::Pads::migrateControllerBindings(stamped));
    EXPECT_EQ(stamped, before);
}

TEST(PadConfig, BindingsMoveBetweenPads) {
    auto from = nlohmann::json::parse(c_glfwPads)[0];
    PCSX::Pads::migrateKeyboardBindings(from);
    PCSX::Pads::migrateControllerBindings(from);
    from["Keyboard_PadCross"] = SDL_SCANCODE_M;
    auto to = nlohmann::json::parse(c_glfwPads)[1];
    PCSX::Pads::migrateKeyboardBindings(to);
    PCSX::Pads::migrateControllerBindings(to);
    to["MouseSensitivityX"] = 2.0;

    const auto file = PCSX::Pads::getBindings(from);
    EXPECT_EQ(file.count("Connected"), 0);
    EXPECT_EQ(file.count("ID"), 0);
    EXPECT_TRUE(PCSX::Pads::applyBindings(to, file));
    EXPECT_EQ(PCSX::Pads::getBindings(to), file);
    // What isn't a binding stays.
    EXPECT_EQ(to["Connected"], false);
    EXPECT_EQ(to["MouseSensitivityX"], 2.0);
}

TEST(PadConfig, BindingsOfAGlfwBuildAreMigrated) {
    const auto old = nlohmann::json::parse(c_glfwPads)[0];
    auto pad = nlohmann::json::object();
    EXPECT_TRUE(PCSX::Pads::applyBindings(pad, old));
    EXPECT_EQ(pad["Keyboard_PadL1"], SDL_SCANCODE_Q);
    expectSdlControllerDefaults(pad);
}

TEST(PadConfig, OtherFilesAreRefused) {
    const auto before = PCSX::Pads::getBindings(nlohmann::json::parse(c_glfwPads)[0]);
    auto pad = before;
    EXPECT_FALSE(PCSX::Pads::applyBindings(pad, nlohmann::json::parse("not json", nullptr, false)));
    EXPECT_FALSE(PCSX::Pads::applyBindings(pad, nlohmann::json::array()));
    EXPECT_FALSE(PCSX::Pads::applyBindings(pad, {{"name", "something else"}}));
    EXPECT_FALSE(PCSX::Pads::applyBindings(pad, {{"KeyboardBindingsVersion", 1}}));
    EXPECT_FALSE(PCSX::Pads::applyBindings(pad, {{"Keyboard_PadUp", "W"}, {"Keyboard_PadDown", 22}}));
    EXPECT_EQ(pad, before);
}

TEST(PadConfig, MultitapSlotsAreKept) {
    PCSX::Tests::TestSystem system;
    auto* const old = std::exchange(PCSX::g_system, &system);
    {
        std::unique_ptr<PCSX::Pads> pads(PCSX::Pads::factory());
        // From before the slots had settings: two pads, and nothing in the slots.
        auto two = nlohmann::json::array({{{"Connected", true}, {"Multitap", true}}, nlohmann::json::object()});
        pads->setCfg({{"pads", two}});
        auto cfg = pads->getCfg();
        ASSERT_EQ(cfg.size(), 8);
        EXPECT_EQ(cfg[0]["Multitap"], true);
        for (unsigned i = 1; i < 8; i++) EXPECT_EQ(cfg[i]["Connected"], false) << i;

        for (unsigned i = 2; i < 8; i++) {
            cfg[i]["Connected"] = true;
            cfg[i]["Keyboard_PadCross"] = 100 + i;
        }
        pads->setDefaults();
        EXPECT_EQ(pads->getCfg()[4]["Connected"], false);
        pads->setCfg({{"pads", cfg}});
        EXPECT_EQ(pads->getCfg(), cfg);
    }
    PCSX::g_system = old;
}

namespace {

// The buttons of the pad word, in its bit order.
enum : uint16_t {
    SELECT = 1 << 0,
    START = 1 << 3,
    UP = 1 << 4,
    RIGHT = 1 << 5,
    DOWN = 1 << 6,
    LEFT = 1 << 7,
    L2 = 1 << 8,
    R2 = 1 << 9,
    L1 = 1 << 10,
    R1 = 1 << 11,
    TRIANGLE = 1 << 12,
    CIRCLE = 1 << 13,
    CROSS = 1 << 14,
    SQUARE = 1 << 15,
};

// What the one-handle Densha de GO! controller holds down at each position of its handle, from
// https://traincontrollerdb.marcriera.cat/hardware/tech/console_controllers/ and
// https://traincontrollerdb.marcriera.cat/hardware/tcpp20001/, and the axis value of the same notch on the
// ZUIKI Mascon, from https://traincontrollerdb.marcriera.cat/hardware/zkns001/.
struct DenshaPosition {
    const char* name;
    uint16_t pressed;
    uint8_t mascon;
};
const DenshaPosition c_denshaPositions[] = {
    {"EMERGENCY", UP | DOWN | LEFT | RIGHT, 0x00},
    {"B8", UP | DOWN | LEFT | RIGHT | L2 | R1, 0x05},
    {"B7", UP | DOWN | LEFT | RIGHT | L1 | L2 | R1, 0x13},
    {"B6", UP | DOWN | LEFT | RIGHT | R2, 0x20},
    {"B5", UP | DOWN | LEFT | RIGHT | L1 | R2, 0x2e},
    {"B4", UP | DOWN | LEFT | RIGHT | L2 | R2, 0x3c},
    {"B3", UP | DOWN | LEFT | RIGHT | L1 | L2 | R2, 0x49},
    {"B2", UP | DOWN | LEFT | RIGHT | R1 | R2, 0x57},
    {"B1", UP | DOWN | LEFT | RIGHT | L1 | R1 | R2, 0x65},
    {"N", UP | DOWN | LEFT | RIGHT | L2 | R1 | R2, 0x80},
    {"P1", UP | DOWN | RIGHT | TRIANGLE | L2 | R1 | R2, 0x9f},
    {"P2", UP | DOWN | RIGHT | L2 | R1 | R2, 0xb7},
    {"P3", UP | DOWN | LEFT | TRIANGLE | L2 | R1 | R2, 0xce},
    {"P4", UP | DOWN | LEFT | L2 | R1 | R2, 0xe6},
    {"P5", UP | DOWN | TRIANGLE | L2 | R1 | R2, 0xff},
};
static_assert(std::size(c_denshaPositions) == PCSX::Pads::c_denshaLast + 1);

// The pad word with these buttons down.
constexpr uint16_t word(unsigned pressed) { return static_cast<uint16_t>(~pressed); }

}  // namespace

TEST(PadDensha, EveryPositionHoldsItsButtons) {
    for (int i = 0; i <= PCSX::Pads::c_denshaLast; i++) {
        EXPECT_EQ(PCSX::Pads::denshaHandleWord(i, word(0)), word(c_denshaPositions[i].pressed))
            << c_denshaPositions[i].name;
    }
}

TEST(PadDensha, HandleButtonsHaveNoEffect) {
    for (int i = 0; i <= PCSX::Pads::c_denshaLast; i++) {
        const auto& position = c_denshaPositions[i];
        for (const uint16_t button : {UP, DOWN, LEFT, RIGHT, TRIANGLE, L1, L2, R1, R2}) {
            EXPECT_EQ(PCSX::Pads::denshaHandleWord(i, word(button)), word(position.pressed))
                << position.name << ", button " << button;
        }
        for (const uint16_t button : {SELECT, START, SQUARE, CROSS, CIRCLE}) {
            EXPECT_EQ(PCSX::Pads::denshaHandleWord(i, word(button)), word(position.pressed | button))
                << position.name << ", button " << button;
        }
    }
}

TEST(PadDensha, AxisGivesTheNearestPosition) {
    for (int i = 0; i <= PCSX::Pads::c_denshaLast; i++) {
        for (const int offset : {-1, 0, 1}) {
            const int value = c_denshaPositions[i].mascon + offset;
            if (value < 0x00 || value > 0xff) continue;
            // SDL spreads the byte over its own range.
            const int16_t axis = value * 257 - 32768;
            EXPECT_EQ(PCSX::Pads::denshaPositionFromAxis(axis), i) << c_denshaPositions[i].name << ", axis " << axis;
        }
    }
    EXPECT_EQ(PCSX::Pads::denshaPositionFromAxis(0), PCSX::Pads::c_denshaNeutral);
}

TEST(PadDensha, KeysMoveOneNotchPerPress) {
    constexpr int N = PCSX::Pads::c_denshaNeutral;
    EXPECT_EQ(PCSX::Pads::denshaStep(N, word(0), word(UP)), N - 1);
    EXPECT_EQ(PCSX::Pads::denshaStep(N, word(0), word(DOWN)), N + 1);
    // Held, with and without another button, and released.
    for (const uint16_t key : {UP, DOWN}) {
        EXPECT_EQ(PCSX::Pads::denshaStep(N, word(key), word(key)), N);
        EXPECT_EQ(PCSX::Pads::denshaStep(N, word(key), word(key | CROSS)), N);
        EXPECT_EQ(PCSX::Pads::denshaStep(N, word(key), word(0)), N);
    }
    // Both ends of the handle.
    EXPECT_EQ(PCSX::Pads::denshaStep(PCSX::Pads::c_denshaEmergency, word(0), word(UP)), PCSX::Pads::c_denshaEmergency);
    EXPECT_EQ(PCSX::Pads::denshaStep(PCSX::Pads::c_denshaLast, word(0), word(DOWN)), PCSX::Pads::c_denshaLast);
}
