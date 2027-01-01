/***************************************************************************
 *   Copyright (C) 2019 PCSX-Redux authors                                 *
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

#pragma once

#include <stdio.h>

#include "json.hpp"
#include "lua/luawrapper.h"

using json = nlohmann::json;

namespace PCSX {

class GUI;

class Pads {
  public:
    enum class Port { Port1 = 0, Port2 };

    virtual ~Pads() = default;

    virtual void init() = 0;
    virtual void shutdown() = 0;
    // Starts an access to the device at address on port: 1 is the pad plugged into the port, or slot A of a
    // multitap there, and 2 to 4 are multitap slots B to D. Returns false when nothing answers the address,
    // and otherwise sets reply to the first byte the device sends.
    virtual bool startPoll(Port port, uint8_t address, uint8_t& reply) = 0;
    // Whether a multitap is plugged into port, which makes addresses 2 to 4 answer.
    virtual bool hasMultitap(Port port) = 0;
    virtual uint8_t poll(uint8_t value, Port port, uint32_t& padState) = 0;

    virtual json getCfg() = 0;
    virtual void setCfg(const json& j) = 0;
    // Rewrites keyboard bindings saved by the GLFW builds as SDL scancodes.
    // Returns true if the pad's config was migrated.
    static bool migrateKeyboardBindings(json& pad);
    // Rewrites controller bindings saved by the GLFW builds as SDL gamepad buttons.
    // Returns true if the pad's config was migrated.
    static bool migrateControllerBindings(json& pad);
    // The part of a pad's config that says which key or button does what.
    static json getBindings(const json& pad);
    // Copies the bindings of a file into a pad's config, and keeps the config's own where the file has none.
    // Returns false, with the config untouched, if the file holds no bindings or one that isn't a number.
    static bool applyBindings(json& pad, const json& bindings);
    // The one-handle Densha de GO! controller (TCPP-20001). Its handle has 15 positions, numbered here from
    // EMERGENCY at 0, through B8 to B1 and N, to P5 at 14.
    static constexpr int c_denshaEmergency = 0;
    static constexpr int c_denshaNeutral = 9;
    static constexpr int c_denshaLast = 14;
    // The pad word the controller sends with the handle at position. buttons is the pad word of the host's own
    // keys or gamepad buttons. In both, bit 0 is SELECT, bit 15 is SQUARE, and a pressed button is 0.
    static uint16_t denshaHandleWord(int position, uint16_t buttons);
    // The handle position for a gamepad's Y axis, in SDL's range: -32768 is up, 32767 is down.
    static int denshaPositionFromAxis(int16_t axis);
    // Where the UP and DOWN bindings move the handle from position. before and now are the host's pad words
    // at the previous poll and at this one.
    static int denshaStep(int position, uint16_t before, uint16_t now);
    virtual void setDefaults() = 0;
    virtual bool configure(PCSX::GUI* gui) = 0;

    virtual void reset() = 0;

    // The buttons held on the first port's pad by a touch screen, on top of those of its own input. A set
    // bit is a pressed button, in the order of the pad's own reply: select, L3, R3, start, up, right, down,
    // left, L2, R2, L1, R1, triangle, circle, cross, square.
    virtual void setTouchButtons(uint16_t pressed) = 0;

    // The part of a pad's protocol state that has to follow a save state: where it is in
    // the current transfer, the reply it is clocking out, and the config/analog modes.
    struct TransferState {
        uint8_t cmd = 0;
        bool configMode = false;
        bool analogMode = false;
        uint32_t bufferLen = 0;
        uint32_t currentByte = 0;
        uint8_t buf[256] = {};
        uint8_t motorMapping[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        bool configCommandsUsed = false;
        uint8_t oldMethodLatch = 0;
        bool analogButtonUsed = false;
        // What the pad sampled when the access started, which it answers with once its reply begins: a
        // multitap's slot D does that some 24 bytes later. Two bytes of buttons, 0 = pressed, then the sticks:
        // right X and Y, left X and Y. Last the type in use and whether a host application plugged the pad in.
        bool hasSample = false;
        uint8_t sample[8] = {};
    };
    // Slot 0 is the pad on the port, or in slot A of a multitap there, and 1 to 3 are slots B to D.
    virtual void getTransferState(Port port, unsigned slot, TransferState& state) = 0;
    virtual void setTransferState(Port port, unsigned slot, const TransferState& state) = 0;

    // A multitap's own side of a transfer: whether the next read is a long one, and where the current access is.
    struct TapState {
        bool request = false;
        bool stale = false;
        bool present = false;
        bool longRead = false;
        bool garbage = false;
        unsigned slot = 0;
        unsigned byte = 0;
        uint8_t command = 0;
        bool connected[4] = {false, false, false, false};
        bool slotAnswering = false;
    };
    virtual TapState getTapState(Port port) = 0;
    virtual void setTapState(Port port, const TapState& state) = 0;

    virtual void rescanGamepads() = 0;
    // 1-based emulated port currently mapped to this SDL controller instance, or 0 if none.
    virtual int portForController(int controllerId) = 0;

    virtual void setLua(PCSX::Lua L) = 0;

    virtual bool isPadConnected(int pad) = 0;

    bool m_showCfg = false;

    enum {
        PAD_STATE_IDLE = 0,
        PAD_STATE_READ_COMMAND = 1,
        PAD_STATE_READ_DATA = 2,
        PAD_STATE_BAD_COMMAND = 3,
    };

    static Pads* factory();
};

}  // namespace PCSX
