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

#define _USE_MATH_DEFINES
#include "core/pad.h"

#include <SDL3/SDL.h>
#include <memory.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <magic_enum/magic_enum_all.hpp>
#include <optional>
#include <utility>

#include "core/psxemulator.h"
#include "core/shmdisplay.h"
#include "core/system.h"
#include "fmt/format.h"
#include "gui/gui.h"
#include "gui/widgets/filedialog.h"
#include "imgui.h"
#include "support/file.h"
#include "support/imgui-helpers.h"
#include "support/strings-helpers.h"

class PadsImpl : public PCSX::Pads {
  public:
    enum class InputType { Auto, Controller, Keyboard };
    enum class PadType { Digital = 0, Analog, Mouse, Negcon, Gun, Guncon, DenshaDeGo };

    // Triggers are reported as axes by SDL but pad bindings treat them as
    // virtual buttons. INVALID is encoded as SDL_GAMEPAD_BUTTON_INVALID (-1) so
    // raw SDL queries naturally short-circuit. The trigger sentinels live above
    // SDL_GAMEPAD_BUTTON_COUNT to avoid collisions with future enum entries.
    static constexpr int PCSX_GAMEPAD_BUTTON_LEFT_TRIGGER = 100;
    static constexpr int PCSX_GAMEPAD_BUTTON_RIGHT_TRIGGER = 101;
    static constexpr int PCSX_GAMEPAD_BUTTON_INVALID = SDL_GAMEPAD_BUTTON_INVALID;

    PadsImpl();
    void init() override;
    void shutdown() override;
    bool startPoll(Port port, uint8_t address, uint8_t& reply) override;
    uint8_t poll(uint8_t value, Port port, uint32_t& padState) override;
    bool hasMultitap(Port port) override;

    json getCfg() override;
    void setCfg(const json& j) override;
    void setDefaults() override;
    bool configure(PCSX::GUI* gui) override;

    void scanGamepads();
    void reset() override;
    void getTransferState(Port port, unsigned slot, TransferState& state) override;
    void setTransferState(Port port, unsigned slot, const TransferState& state) override;
    TapState getTapState(Port port) override;
    void setTapState(Port port, const TapState& state) override;
    void rescanGamepads() override;
    int portForController(int controllerId) override;
    void setTouchButtons(uint16_t pressed) override { m_pads[0].m_data.touchButtons = pressed ^ 0xffff; }
    void map();
    // Both work on m_padForDialog.
    void saveBindings(PCSX::GUI* gui, std::filesystem::path path);
    bool loadBindings(PCSX::GUI* gui, const std::filesystem::path& path);

    void setLua(PCSX::Lua L) override;

    bool isPadConnected(int pad) override {
        if (pad < 1 || pad > m_pads.size()) {
            return false;
        } else {
            return m_pads[pad - 1].isControllerConnected();
        }
    }

  private:
    PCSX::EventBus::Listener m_listener;
    // Open SDL gamepad handles, one per slot we've discovered. nullptr means the
    // slot is unused. The slot index doubles as the user-visible "controller ID"
    // saved in SettingControllerID.
    SDL_Gamepad* m_gamepads[16] = {nullptr};

    // settings block
    // Pad keyboard bindings
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadUp"), SDL_SCANCODE_UP> Keyboard_PadUp;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadRight"), SDL_SCANCODE_RIGHT> Keyboard_PadRight;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadDown"), SDL_SCANCODE_DOWN> Keyboard_PadDown;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadLeft"), SDL_SCANCODE_LEFT> Keyboard_PadLeft;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadCross"), SDL_SCANCODE_X> Keyboard_PadCross;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadTriangle"), SDL_SCANCODE_S> Keyboard_PadTriangle;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadSquare"), SDL_SCANCODE_Z> Keyboard_PadSquare;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadCircle"), SDL_SCANCODE_D> Keyboard_PadCircle;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadSelect"), SDL_SCANCODE_BACKSPACE> Keyboard_PadSelect;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadSstart"), SDL_SCANCODE_RETURN> Keyboard_PadStart;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadL1"), SDL_SCANCODE_Q> Keyboard_PadL1;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadL2"), SDL_SCANCODE_A> Keyboard_PadL2;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadL3"), SDL_SCANCODE_W> Keyboard_PadL3;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadR1"), SDL_SCANCODE_R> Keyboard_PadR1;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadR2"), SDL_SCANCODE_F> Keyboard_PadR2;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_PadR3"), SDL_SCANCODE_T> Keyboard_PadR3;
    typedef PCSX::Setting<int, TYPESTRING("Keyboard_AnalogMode"), SDL_SCANCODE_UNKNOWN> Keyboard_AnalogMode;

    // Pad controller bindings. Defaults reference SDL gamepad button enums
    // (PS-style face buttons via SDL_GAMEPAD_BUTTON_SOUTH/EAST/WEST/NORTH).
    // Existing user configs that hand-edited these values to GLFW button enums
    // will not round-trip; the in-tree UI does not expose per-button rebinding,
    // so the impact is limited to hand-rolled JSON.
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadUp"), SDL_GAMEPAD_BUTTON_DPAD_UP> Controller_PadUp;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadRight"), SDL_GAMEPAD_BUTTON_DPAD_RIGHT> Controller_PadRight;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadDown"), SDL_GAMEPAD_BUTTON_DPAD_DOWN> Controller_PadDown;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadLeft"), SDL_GAMEPAD_BUTTON_DPAD_LEFT> Controller_PadLeft;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadCross"), SDL_GAMEPAD_BUTTON_SOUTH> Controller_PadCross;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadTriangle"), SDL_GAMEPAD_BUTTON_NORTH> Controller_PadTriangle;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadSquare"), SDL_GAMEPAD_BUTTON_WEST> Controller_PadSquare;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadCircle"), SDL_GAMEPAD_BUTTON_EAST> Controller_PadCircle;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadSelect"), SDL_GAMEPAD_BUTTON_BACK> Controller_PadSelect;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadSstart"), SDL_GAMEPAD_BUTTON_START> Controller_PadStart;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadL1"), SDL_GAMEPAD_BUTTON_LEFT_SHOULDER> Controller_PadL1;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadL2"), PCSX_GAMEPAD_BUTTON_LEFT_TRIGGER> Controller_PadL2;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadL3"), SDL_GAMEPAD_BUTTON_LEFT_STICK> Controller_PadL3;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadR1"), SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER> Controller_PadR1;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadR2"), PCSX_GAMEPAD_BUTTON_RIGHT_TRIGGER> Controller_PadR2;
    typedef PCSX::Setting<int, TYPESTRING("Controller_PadR3"), SDL_GAMEPAD_BUTTON_RIGHT_STICK> Controller_PadR3;

    typedef PCSX::Setting<InputType, TYPESTRING("PadType"), InputType::Auto> SettingInputType;
    // These typestrings are kind of odd, but it's best not to change so as not to break old config files
    typedef PCSX::Setting<PadType, TYPESTRING("DeviceType"), PadType::Digital> SettingDeviceType;
    typedef PCSX::Setting<int, TYPESTRING("ID")> SettingControllerID;

    typedef PCSX::Setting<bool, TYPESTRING("Connected")> SettingConnected;
    typedef PCSX::Setting<bool, TYPESTRING("Rumble"), true> SettingRumble;
    // A multitap (SCPH-1070) between the port and this pad, which becomes the tap's slot A.
    typedef PCSX::Setting<bool, TYPESTRING("Multitap"), false> SettingMultitap;
    // Default sensitivity = 5/10 = 0.5
    typedef PCSX::SettingFloat<TYPESTRING("MouseSensitivityX"), 5, 10> SettingMouseSensitivityX;
    typedef PCSX::SettingFloat<TYPESTRING("MouseSensitivityY"), 5, 10> SettingMouseSensitivityY;
    // Absent in configs from before keyboard bindings were stored as SDL scancodes.
    typedef PCSX::Setting<int, TYPESTRING("KeyboardBindingsVersion"), 1> SettingKeyboardBindingsVersion;
    // Absent in configs from before controller bindings were stored as SDL gamepad buttons.
    typedef PCSX::Setting<int, TYPESTRING("ControllerBindingsVersion"), 1> SettingControllerBindingsVersion;

    typedef PCSX::Settings<
        Keyboard_PadUp, Keyboard_PadRight, Keyboard_PadDown, Keyboard_PadLeft, Keyboard_PadCross, Keyboard_PadTriangle,
        Keyboard_PadSquare, Keyboard_PadCircle, Keyboard_PadSelect, Keyboard_PadStart, Keyboard_PadL1, Keyboard_PadL2,
        Keyboard_PadL3, Keyboard_PadR1, Keyboard_PadR2, Keyboard_PadR3, Keyboard_AnalogMode, Controller_PadUp,
        Controller_PadRight, Controller_PadDown, Controller_PadLeft, Controller_PadCross, Controller_PadTriangle,
        Controller_PadSquare, Controller_PadCircle, Controller_PadSelect, Controller_PadStart, Controller_PadL1,
        Controller_PadL2, Controller_PadL3, Controller_PadR1, Controller_PadR2, Controller_PadR3, SettingInputType,
        SettingDeviceType, SettingControllerID, SettingConnected, SettingRumble, SettingMouseSensitivityX,
        SettingMouseSensitivityY, SettingKeyboardBindingsVersion, SettingControllerBindingsVersion, SettingMultitap>
        PadSettings;

    struct PadData {
        // status of buttons - every controller fills this field
        uint16_t buttonStatus;

        // overriding from Lua
        uint16_t overrides = 0xffff;

        // input from a host application, see ShmDisplay
        uint16_t hostButtons = 0xffff;

        // input from a touch screen, see setTouchButtons
        uint16_t touchButtons = 0xffff;

        // Analog stick values in range (0 - 255) where 128 = center
        uint8_t rightJoyX = 0x80, rightJoyY = 0x80, leftJoyX = 0x80, leftJoyY = 0x80;
    };

    enum class PadCommands : uint8_t {
        Idle = 0x00,
        Read = 0x42,
        SetConfigMode = 0x43,
        SetAnalogMode = 0x44,
        GetAnalogMode = 0x45,
        Unknown46 = 0x46,
        Unknown47 = 0x47,
        Unknown4C = 0x4C,
        UnlockRumble = 0x4D
    };

    struct Pad {
        uint8_t startPoll();
        uint8_t read();
        uint8_t poll(uint8_t value, uint32_t& padState);
        uint8_t doDualshockCommand(uint32_t& padState);
        void getButtons();
        // Turns the host's pad word into the Densha de GO! controller's. stick is the gamepad's Y axis, when
        // there's a gamepad to read.
        void applyDensha(std::optional<int16_t> stick);
        // The buttons of a GunCon, which are Circle, Start and Cross of a pad, and the place it points at.
        static constexpr uint16_t c_gunTrigger = 1 << 13, c_gunA = 1 << 3, c_gunB = 1 << 14;
        void applyGuncon();
        // The pad word the guest reads.
        uint16_t guestButtons() const;
        struct GamepadState {
            bool buttons[SDL_GAMEPAD_BUTTON_COUNT];
            float axes[SDL_GAMEPAD_AXIS_COUNT];  // normalized to [-1, 1] like GLFW reported
        };
        bool isControllerButtonPressed(int button, const GamepadState& state);
        bool isControllerConnected() { return m_settings.get<SettingConnected>(); }

        json getCfg();
        void setCfg(const json& j);
        void setDefaults(bool firstController);
        void map();
        void reset();

        bool configure();
        void keyboardEvent(const PCSX::Events::Keyboard&);
        int& getButtonFromGUIIndex(int buttonIndex);

        int m_scancodes[16];
        int m_padMapping[16];
        // m_type is the configured device, m_activeType the one in use, which the host can override.
        PadType m_type = PadType::Digital;
        PadType m_activeType = PadType::Digital;
        // The host picked this pad's device through -shmdisplay, so it is plugged in for this poll
        // whatever the Connected setting says.
        bool m_hostConnected = false;
        PadData m_data;
        // The Densha de GO! handle, the host's pad word at the previous poll, and whether a stick set the handle.
        int m_denshaPosition = c_denshaNeutral;
        uint16_t m_denshaKeys = 0xffff;
        bool m_denshaFromStick = false;
        // The port the pad is plugged into, and whose host mouse fields feed it, or -1 for multitap slots B to D.
        int m_port = -1;

        SDL_Gamepad* m_gamepad = nullptr;
        int m_buttonToWait = -1;
        bool m_changed = false;

        bool m_configMode = false;
        bool m_analogMode = false;

        // Rumble. m_motorMapping holds the six bytes last set by config command 4Dh.
        // Each entry says what the matching byte of the 42h read command drives:
        // 00h = right/small motor (bit0, on/off), 01h = left/large motor (bit0-7,
        // analog), FFh = nothing. All FFh is the power-on state, in which the pad
        // still honours the old one-motor method, until config commands are used at
        // all -- after that the old method is gone for good.
        uint8_t m_motorMapping[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        bool m_configCommandsUsed = false;
        // The Analog button was pushed after config commands: the second ID byte is then 00h and not 5Ah.
        bool m_analogButtonUsed = false;
        void setAnalogFromButton(bool analog) {
            if (analog == m_analogMode) return;
            m_analogMode = analog;
            if (m_configCommandsUsed) m_analogButtonUsed = true;
        }
        uint8_t m_motorSmall = 0, m_motorLarge = 0;
        uint8_t m_oldMethodLatch = 0;
        uint16_t m_rumbleAppliedSmall = 0, m_rumbleAppliedLarge = 0;
        uint64_t m_rumbleRefreshedAt = 0;

        void applyRumble(bool force);
        void lockRumble();

        PadSettings m_settings;

        uint8_t m_buf[256] = {};
        int m_bufferLen = 0, m_currentByte = 0;
        uint8_t m_cmd = magic_enum::enum_integer(PadCommands::Idle);

        uint8_t m_stdpar[8] = {0x41, 0x5a, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        uint8_t m_mousepar[6] = {0x12, 0x5a, 0xff, 0xff, 0xff, 0xff};
        uint8_t m_analogpar[8] = {0x73, 0x5a, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    };

    // By SDL scancode: the ImGui frame count when the key was last pressed.
    std::array<int, SDL_SCANCODE_COUNT> m_keyPressFrame;
    bool isKeyDown(int scancode);
    void analogKeyReleased(int scancode);
    int m_keyJustBound = SDL_SCANCODE_UNKNOWN;

    std::array<Pad, 2> m_pads;
    unsigned m_selectedPadForConfig = 0;
    // The pad which was selected when one of the dialogs below was opened.
    unsigned m_padForDialog = 0;
    // Made when the window first opens: they need the emulator's settings, which the constructor can't reach.
    std::optional<PCSX::Widgets::FileDialog<PCSX::Widgets::FileDialogMode::Save>> m_saveBindingsDialog;
    std::optional<PCSX::Widgets::FileDialog<>> m_loadBindingsDialog;

    // A multitap, SCPH-1070. Slot A is the port's own pad, m_pads[port]. Slots B to D are pads with settings of
    // their own, and the host can fill them too, through hostSlotPads: one that isn't connected in the settings is
    // then a plain digital pad. See the psx-spx multitap page.
    //   request: set by the third byte of a read of slot A: the next access to address 1 is the long read.
    //   stale: set by a long read whose slot A block the host did not start with 42h: a long read next is garbage.
    // The rest is per access.
    struct Multitap : public TapState {
        std::array<Pad, 3> slots;
    };
    std::array<Multitap, 2> m_taps;

    // Every pad there can be, in the order of the settings: the two ports, then slots B to D of the tap on port 1,
    // and those of the tap on port 2.
    static constexpr unsigned c_portPads = 2;
    static constexpr unsigned c_tapPads = 3;
    static constexpr unsigned c_allPads = c_portPads + 2 * c_tapPads;
    static constexpr unsigned portOf(unsigned pad) { return pad < c_portPads ? pad : (pad - c_portPads) / c_tapPads; }
    // 0 for slot A or a pad right on the port, 1 to 3 for B to D.
    static constexpr unsigned slotOf(unsigned pad) { return pad < c_portPads ? 0 : (pad - c_portPads) % c_tapPads + 1; }
    Pad& padAt(unsigned pad) { return tapSlot(portOf(pad), slotOf(pad)); }

    Pad& tapSlot(int port, unsigned slot) { return slot == 0 ? m_pads[port] : m_taps[port].slots[slot - 1]; }
    uint8_t pollLong(Multitap& tap, int port, uint8_t value, uint32_t& padState);
};

static PadsImpl* s_pads = nullptr;

// GLFW key code -> SDL scancode, for configs written by the GLFW builds. GLFW
// keys are physical keys named after the US layout, same as SDL scancodes.
static std::optional<int> GlfwKeyToScancode(int key) {
    if (key >= 65 && key <= 90) return SDL_SCANCODE_A + (key - 65);        // A-Z
    if (key >= 49 && key <= 57) return SDL_SCANCODE_1 + (key - 49);        // 1-9
    if (key >= 290 && key <= 301) return SDL_SCANCODE_F1 + (key - 290);    // F1-F12
    if (key >= 302 && key <= 313) return SDL_SCANCODE_F13 + (key - 302);   // F13-F24
    if (key >= 321 && key <= 329) return SDL_SCANCODE_KP_1 + (key - 321);  // KP_1-KP_9
    switch (key) {
        case -1:  // UNKNOWN
            return SDL_SCANCODE_UNKNOWN;
        case 32:  // SPACE
            return SDL_SCANCODE_SPACE;
        case 39:  // APOSTROPHE
            return SDL_SCANCODE_APOSTROPHE;
        case 44:  // COMMA
            return SDL_SCANCODE_COMMA;
        case 45:  // MINUS
            return SDL_SCANCODE_MINUS;
        case 46:  // PERIOD
            return SDL_SCANCODE_PERIOD;
        case 47:  // SLASH
            return SDL_SCANCODE_SLASH;
        case 48:  // 0
            return SDL_SCANCODE_0;
        case 59:  // SEMICOLON
            return SDL_SCANCODE_SEMICOLON;
        case 61:  // EQUAL
            return SDL_SCANCODE_EQUALS;
        case 91:  // LEFT_BRACKET
            return SDL_SCANCODE_LEFTBRACKET;
        case 92:  // BACKSLASH
            return SDL_SCANCODE_BACKSLASH;
        case 93:  // RIGHT_BRACKET
            return SDL_SCANCODE_RIGHTBRACKET;
        case 96:  // GRAVE_ACCENT
            return SDL_SCANCODE_GRAVE;
        // GLFW reports the ISO key left of Z as WORLD_2 on Windows and WORLD_1 elsewhere.
        case 161:  // WORLD_1
            return SDL_SCANCODE_NONUSBACKSLASH;
        case 162:  // WORLD_2
            return SDL_SCANCODE_NONUSBACKSLASH;
        case 256:  // ESCAPE
            return SDL_SCANCODE_ESCAPE;
        case 257:  // ENTER
            return SDL_SCANCODE_RETURN;
        case 258:  // TAB
            return SDL_SCANCODE_TAB;
        case 259:  // BACKSPACE
            return SDL_SCANCODE_BACKSPACE;
        case 260:  // INSERT
            return SDL_SCANCODE_INSERT;
        case 261:  // DELETE
            return SDL_SCANCODE_DELETE;
        case 262:  // RIGHT
            return SDL_SCANCODE_RIGHT;
        case 263:  // LEFT
            return SDL_SCANCODE_LEFT;
        case 264:  // DOWN
            return SDL_SCANCODE_DOWN;
        case 265:  // UP
            return SDL_SCANCODE_UP;
        case 266:  // PAGE_UP
            return SDL_SCANCODE_PAGEUP;
        case 267:  // PAGE_DOWN
            return SDL_SCANCODE_PAGEDOWN;
        case 268:  // HOME
            return SDL_SCANCODE_HOME;
        case 269:  // END
            return SDL_SCANCODE_END;
        case 280:  // CAPS_LOCK
            return SDL_SCANCODE_CAPSLOCK;
        case 281:  // SCROLL_LOCK
            return SDL_SCANCODE_SCROLLLOCK;
        case 282:  // NUM_LOCK
            return SDL_SCANCODE_NUMLOCKCLEAR;
        case 283:  // PRINT_SCREEN
            return SDL_SCANCODE_PRINTSCREEN;
        case 284:  // PAUSE
            return SDL_SCANCODE_PAUSE;
        case 314:  // F25, no SDL equivalent
            return SDL_SCANCODE_UNKNOWN;
        case 320:  // KP_0
            return SDL_SCANCODE_KP_0;
        case 330:  // KP_DECIMAL
            return SDL_SCANCODE_KP_PERIOD;
        case 331:  // KP_DIVIDE
            return SDL_SCANCODE_KP_DIVIDE;
        case 332:  // KP_MULTIPLY
            return SDL_SCANCODE_KP_MULTIPLY;
        case 333:  // KP_SUBTRACT
            return SDL_SCANCODE_KP_MINUS;
        case 334:  // KP_ADD
            return SDL_SCANCODE_KP_PLUS;
        case 335:  // KP_ENTER
            return SDL_SCANCODE_KP_ENTER;
        case 336:  // KP_EQUAL
            return SDL_SCANCODE_KP_EQUALS;
        case 340:  // LEFT_SHIFT
            return SDL_SCANCODE_LSHIFT;
        case 341:  // LEFT_CONTROL
            return SDL_SCANCODE_LCTRL;
        case 342:  // LEFT_ALT
            return SDL_SCANCODE_LALT;
        case 343:  // LEFT_SUPER
            return SDL_SCANCODE_LGUI;
        case 344:  // RIGHT_SHIFT
            return SDL_SCANCODE_RSHIFT;
        case 345:  // RIGHT_CONTROL
            return SDL_SCANCODE_RCTRL;
        case 346:  // RIGHT_ALT
            return SDL_SCANCODE_RALT;
        case 347:  // RIGHT_SUPER
            return SDL_SCANCODE_RGUI;
        case 348:  // MENU
            return SDL_SCANCODE_APPLICATION;
        default:
            return std::nullopt;
    }
}

bool PCSX::Pads::migrateKeyboardBindings(json& pad) {
    static constexpr const char* c_keys[] = {
        "Keyboard_PadUp",       "Keyboard_PadRight",   "Keyboard_PadDown",   "Keyboard_PadLeft",   "Keyboard_PadCross",
        "Keyboard_PadTriangle", "Keyboard_PadSquare",  "Keyboard_PadCircle", "Keyboard_PadSelect", "Keyboard_PadSstart",
        "Keyboard_PadL1",       "Keyboard_PadL2",      "Keyboard_PadL3",     "Keyboard_PadR1",     "Keyboard_PadR2",
        "Keyboard_PadR3",       "Keyboard_AnalogMode",
    };
    if (!pad.is_object() || pad.contains("KeyboardBindingsVersion")) return false;
    pad["KeyboardBindingsVersion"] = 1;

    // Unstamped configs come from GLFW builds, or from SDL builds that predate the
    // stamp. GLFW wrote -1 for an unbound key and 256 and up for named keys like
    // the arrows. SDL writes 0 for unbound, and its scancodes from 256 up are
    // mode and media keys nobody binds to a pad. A value that is not a GLFW key
    // at all can only be a scancode, so any of those leaves the config alone.
    bool glfw = false;
    for (auto key : c_keys) {
        if (!pad.contains(key) || !pad[key].is_number_integer()) continue;
        int value = pad[key].get<int>();
        if (!GlfwKeyToScancode(value)) return false;
        if (value < 0 || value >= 256) glfw = true;
    }
    if (!glfw) return false;

    for (auto key : c_keys) {
        if (!pad.contains(key) || !pad[key].is_number_integer()) continue;
        pad[key] = *GlfwKeyToScancode(pad[key].get<int>());
    }
    return true;
}

bool PCSX::Pads::migrateControllerBindings(json& pad) {
    static constexpr const char* c_keys[] = {
        "Controller_PadUp",     "Controller_PadRight",    "Controller_PadDown",   "Controller_PadLeft",
        "Controller_PadCross",  "Controller_PadTriangle", "Controller_PadSquare", "Controller_PadCircle",
        "Controller_PadSelect", "Controller_PadSstart",   "Controller_PadL1",     "Controller_PadL2",
        "Controller_PadL3",     "Controller_PadR1",       "Controller_PadR2",     "Controller_PadR3",
    };
    // GLFW_GAMEPAD_BUTTON_* in order, then the GLFW builds' LEFT_TRIGGER, RIGHT_TRIGGER and INVALID
    // sentinels, which were GLFW_GAMEPAD_BUTTON_LAST + 1 to + 3.
    static constexpr int c_glfwToSdl[] = {
        SDL_GAMEPAD_BUTTON_SOUTH,
        SDL_GAMEPAD_BUTTON_EAST,
        SDL_GAMEPAD_BUTTON_WEST,
        SDL_GAMEPAD_BUTTON_NORTH,
        SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
        SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
        SDL_GAMEPAD_BUTTON_BACK,
        SDL_GAMEPAD_BUTTON_START,
        SDL_GAMEPAD_BUTTON_GUIDE,
        SDL_GAMEPAD_BUTTON_LEFT_STICK,
        SDL_GAMEPAD_BUTTON_RIGHT_STICK,
        SDL_GAMEPAD_BUTTON_DPAD_UP,
        SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
        SDL_GAMEPAD_BUTTON_DPAD_DOWN,
        SDL_GAMEPAD_BUTTON_DPAD_LEFT,
        PadsImpl::PCSX_GAMEPAD_BUTTON_LEFT_TRIGGER,
        PadsImpl::PCSX_GAMEPAD_BUTTON_RIGHT_TRIGGER,
        PadsImpl::PCSX_GAMEPAD_BUTTON_INVALID,
    };
    static constexpr int c_glfwCount = sizeof(c_glfwToSdl) / sizeof(c_glfwToSdl[0]);
    if (!pad.is_object() || pad.contains("ControllerBindingsVersion")) return false;
    pad["ControllerBindingsVersion"] = 1;

    // Unstamped configs come from GLFW builds, or from SDL builds that predate the
    // stamp. SDL builds write 100 and 101 for the triggers and -1 for unbound, none
    // of which is a GLFW value, so any of those leaves the config alone. GLFW builds
    // wrote 15 and 16 for the triggers, which SDL builds only produce if hand-edited.
    bool glfw = false;
    for (auto key : c_keys) {
        if (!pad.contains(key) || !pad[key].is_number_integer()) continue;
        int value = pad[key].get<int>();
        if (value < 0 || value >= c_glfwCount) return false;
        if (value >= 15) glfw = true;
    }
    if (!glfw) return false;

    for (auto key : c_keys) {
        if (!pad.contains(key) || !pad[key].is_number_integer()) continue;
        pad[key] = c_glfwToSdl[pad[key].get<int>()];
    }
    return true;
}

static bool isBinding(const std::string& key) {
    return PCSX::StringsHelpers::startsWith(key, "Keyboard_") || PCSX::StringsHelpers::startsWith(key, "Controller_");
}

static bool isBindingOrVersion(const std::string& key) {
    return isBinding(key) || key == "KeyboardBindingsVersion" || key == "ControllerBindingsVersion";
}

json PCSX::Pads::getBindings(const json& pad) {
    json ret = json::object();
    for (auto& [key, value] : pad.items()) {
        if (isBindingOrVersion(key)) ret[key] = value;
    }
    return ret;
}

bool PCSX::Pads::applyBindings(json& pad, const json& bindings) {
    if (!bindings.is_object()) return false;
    json cleaned = getBindings(bindings);
    bool found = false;
    for (auto& [key, value] : cleaned.items()) {
        if (!value.is_number_integer()) return false;
        found |= isBinding(key);
    }
    if (!found) return false;
    migrateKeyboardBindings(cleaned);
    migrateControllerBindings(cleaned);
    pad.update(cleaned);
    return true;
}

void PadsImpl::init() {
    s_pads = this;
    // Without this, SDL drops the buttons and axes while another program has the focus.
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        PCSX::g_system->log(PCSX::LogClass::UI, "SDL_InitSubSystem(SDL_INIT_GAMEPAD) failed: %s\n", SDL_GetError());
    }
    scanGamepads();
    reset();
    map();
}

void PadsImpl::shutdown() {
    // Motors first: SDL_CloseGamepad on a rumbling pad leaves it buzzing on some
    // backends, and the handles are still live here.
    for (unsigned i = 0; i < c_allPads; i++) padAt(i).lockRumble();
    for (auto& g : m_gamepads) {
        if (g) {
            SDL_CloseGamepad(g);
            g = nullptr;
        }
    }
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    s_pads = nullptr;
}

PadsImpl::PadsImpl() : m_listener(PCSX::g_system->m_eventBus) {
    m_keyPressFrame.fill(-1);
    m_pads[0].m_port = 0;
    m_pads[1].m_port = 1;
    m_listener.listen<PCSX::Events::Keyboard>([this](const auto& event) {
        if (event.scancode <= SDL_SCANCODE_UNKNOWN || event.scancode >= SDL_SCANCODE_COUNT) return;
        if (event.action == 1 && ImGui::GetCurrentContext()) m_keyPressFrame[event.scancode] = ImGui::GetFrameCount();
        if (event.action == 0) analogKeyReleased(event.scancode);
        if (m_showCfg && event.action == 1) {
            auto& pad = padAt(m_selectedPadForConfig);
            if (pad.m_buttonToWait != -1) m_keyJustBound = event.scancode;
            pad.keyboardEvent(event);
        }
    });
}

void PadsImpl::scanGamepads() {
    // Close any currently-open handles so re-scans (e.g. after hotplug) don't
    // leak. m_gamepad pointers in each Pad become stale here; the caller is
    // expected to follow up with map() to re-resolve them. Stop the motors before
    // closing, as in shutdown(); the pads keep their motor state, and map() makes
    // the next refresh re-apply it to the re-opened handle.
    for (auto& g : m_gamepads) {
        if (g) {
            SDL_RumbleGamepad(g, 0, 0, 0);
            SDL_CloseGamepad(g);
            g = nullptr;
        }
    }
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    if (!ids) return;
    const unsigned slots = sizeof(m_gamepads) / sizeof(m_gamepads[0]);
    for (int i = 0; i < count && static_cast<unsigned>(i) < slots; i++) {
        m_gamepads[i] = SDL_OpenGamepad(ids[i]);
    }
    SDL_free(ids);
}

void PadsImpl::reset() {
    m_pads[0].reset();
    m_pads[1].reset();
    for (auto& tap : m_taps) {
        for (auto& slot : tap.slots) slot.reset();
        tap.request = false;
        tap.stale = false;
        tap.longRead = false;
        tap.garbage = false;
    }
}

void PadsImpl::getTransferState(Port port, unsigned slot, TransferState& state) {
    const Pad& pad = tapSlot(magic_enum::enum_integer(port), slot);
    state.cmd = pad.m_cmd;
    state.configMode = pad.m_configMode;
    state.analogMode = pad.m_analogMode;
    state.bufferLen = pad.m_bufferLen;
    state.currentByte = pad.m_currentByte;
    std::memcpy(state.buf, pad.m_buf, sizeof(state.buf));
    std::memcpy(state.motorMapping, pad.m_motorMapping, sizeof(state.motorMapping));
    state.configCommandsUsed = pad.m_configCommandsUsed;
    state.oldMethodLatch = pad.m_oldMethodLatch;
    state.analogButtonUsed = pad.m_analogButtonUsed;
    const PadData& data = pad.m_data;
    // The word of a Densha de GO! controller has the host application's buttons in it already.
    const uint16_t host = pad.m_activeType == PadType::DenshaDeGo ? 0xffff : data.hostButtons;
    const uint16_t buttons = data.buttonStatus & host;
    state.hasSample = true;
    state.sample[0] = buttons & 0xff;
    state.sample[1] = buttons >> 8;
    state.sample[2] = data.rightJoyX;
    state.sample[3] = data.rightJoyY;
    state.sample[4] = data.leftJoyX;
    state.sample[5] = data.leftJoyY;
    state.sample[6] = magic_enum::enum_integer(pad.m_activeType);
    state.sample[7] = pad.m_hostConnected;
}

PCSX::Pads::TapState PadsImpl::getTapState(Port port) { return m_taps[magic_enum::enum_integer(port)]; }

void PadsImpl::setTapState(Port port, const TapState& state) {
    TapState& tap = m_taps[magic_enum::enum_integer(port)];
    tap = state;
    // It picks one of the slots, so a damaged state must not be able to name another.
    tap.slot = std::min(tap.slot, c_tapPads);
}

void PadsImpl::setTransferState(Port port, unsigned slot, const TransferState& state) {
    Pad& pad = tapSlot(magic_enum::enum_integer(port), slot);
    pad.m_cmd = state.cmd;
    pad.m_configMode = state.configMode;
    pad.m_analogMode = state.analogMode;
    // Both index m_buf, so a damaged state must not be able to push them out of it.
    pad.m_bufferLen = std::min<uint32_t>(state.bufferLen, sizeof(pad.m_buf));
    pad.m_currentByte = std::min<uint32_t>(state.currentByte, sizeof(pad.m_buf));
    std::memcpy(pad.m_buf, state.buf, sizeof(pad.m_buf));
    std::memcpy(pad.m_motorMapping, state.motorMapping, sizeof(pad.m_motorMapping));
    pad.m_configCommandsUsed = state.configCommandsUsed;
    pad.m_oldMethodLatch = state.oldMethodLatch;
    pad.m_analogButtonUsed = state.analogButtonUsed;
    if (!state.hasSample) return;
    PadData& data = pad.m_data;
    data.buttonStatus = state.sample[0] | (state.sample[1] << 8);
    data.hostButtons = 0xffff;
    data.rightJoyX = state.sample[2];
    data.rightJoyY = state.sample[3];
    data.leftJoyX = state.sample[4];
    data.leftJoyY = state.sample[5];
    pad.m_activeType = magic_enum::enum_cast<PadType>(state.sample[6]).value_or(pad.m_type);
    pad.m_hostConnected = state.sample[7];
}

void PadsImpl::Pad::reset() {
    // m_analogMode = false;
    m_configMode = false;
    m_cmd = magic_enum::enum_integer(PadCommands::Idle);
    m_bufferLen = 0;
    m_currentByte = 0;
    m_data.buttonStatus = 0xffff;
    m_data.overrides = 0xffff;
    m_denshaKeys = 0xffff;
    lockRumble();
    m_configCommandsUsed = false;
    m_analogButtonUsed = false;
}

// The controller watchdog resets the pad, and hence stops and locks the motors,
// after about a second without communication. Handing SDL that same deadline gets
// us the same behaviour for free when the emulated machine stops polling, whether
// it was paused, reset, or wedged mid-rumble. Refresh at half of it so an effect
// that is still wanted never gets close to expiring.
static constexpr uint32_t c_rumbleDurationMs = 1000;
static constexpr uint64_t c_rumbleRefreshMs = 500;

static bool gamepadHasRumble(SDL_Gamepad* gamepad) {
    if (!gamepad) return false;
    SDL_PropertiesID props = SDL_GetGamepadProperties(gamepad);
    if (!props) return false;
    return SDL_GetBooleanProperty(props, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false);
}

void PadsImpl::Pad::lockRumble() {
    std::memset(m_motorMapping, 0xff, sizeof(m_motorMapping));
    m_oldMethodLatch = 0;
    m_motorSmall = 0;
    m_motorLarge = 0;
    applyRumble(true);
}

void PadsImpl::Pad::applyRumble(bool force) {
    if (!m_gamepad) return;
    const bool enabled = m_settings.get<SettingRumble>() && m_settings.get<SettingConnected>();
    // SDL's low frequency channel is the heavy/left motor, the high frequency one is
    // the light/right motor. M1 is 0..255 analog, M2 is a single on/off bit.
    const uint16_t low = enabled ? static_cast<uint16_t>(m_motorLarge * 0x101) : 0;
    const uint16_t high = (enabled && m_motorSmall) ? 0xffff : 0;
    const uint64_t now = SDL_GetTicks();
    const bool unchanged = (low == m_rumbleAppliedLarge) && (high == m_rumbleAppliedSmall);
    const bool idle = low == 0 && high == 0;

    if (!force && unchanged && (idle || (now - m_rumbleRefreshedAt) < c_rumbleRefreshMs)) return;
    // Stopping is worth issuing even to a pad with no actuator; it is a no-op there.
    if (!idle && !gamepadHasRumble(m_gamepad)) return;

    SDL_RumbleGamepad(m_gamepad, low, high, c_rumbleDurationMs);
    m_rumbleAppliedLarge = low;
    m_rumbleAppliedSmall = high;
    m_rumbleRefreshedAt = now;
}

void PadsImpl::rescanGamepads() {
    // map() resets each pad's m_activeType to the configured m_type; keep the
    // in-use type (game/user analog switch, host override) across the rescan so
    // GUI and non-GUI hotplug callers don't need their own save/restore.
    std::array<PadType, c_allPads> active;
    for (unsigned i = 0; i < c_allPads; i++) active[i] = padAt(i).m_activeType;
    scanGamepads();
    map();
    for (unsigned i = 0; i < c_allPads; i++) padAt(i).m_activeType = active[i];
}

int PadsImpl::portForController(int controllerId) {
    for (unsigned i = 0; i < c_allPads; i++) {
        auto& pad = padAt(i);
        // The settings say nothing while the pad is not connected, nor a slot's without a tap. On a port, a device
        // the host plugs in uses the settings' gamepad too.
        const bool slot = slotOf(i) != 0;
        if (!pad.isControllerConnected() && (slot || !pad.m_hostConnected)) continue;
        if (slot && !hasMultitap(static_cast<Port>(portOf(i)))) continue;
        SDL_Gamepad* g = pad.m_gamepad;
        if (g && SDL_GetGamepadID(g) == static_cast<SDL_JoystickID>(controllerId)) return portOf(i) + 1;
    }
    return 0;
}

void PadsImpl::map() {
    for (unsigned i = 0; i < c_allPads; i++) padAt(i).map();
}

void PadsImpl::Pad::map() {
    int id = m_settings.get<SettingControllerID>();
    const unsigned slots = sizeof(s_pads->m_gamepads) / sizeof(s_pads->m_gamepads[0]);
    m_gamepad = (id >= 0 && static_cast<unsigned>(id) < slots) ? s_pads->m_gamepads[id] : nullptr;
    // The handle may be a freshly opened one that has never been sent anything.
    m_rumbleAppliedSmall = m_rumbleAppliedLarge = 0;
    m_rumbleRefreshedAt = 0;
    m_type = m_settings.get<SettingDeviceType>();
    m_activeType = m_type;

    // L3/R3 are only avalable on analog controllers
    if (m_type == PadType::Analog) {
        m_scancodes[1] = m_settings.get<Keyboard_PadL3>();     // L3
        m_scancodes[2] = m_settings.get<Keyboard_PadR3>();     // R3
        m_padMapping[1] = m_settings.get<Controller_PadL3>();  // L3
        m_padMapping[2] = m_settings.get<Controller_PadR3>();  // R3
    } else {
        m_scancodes[1] = 255;
        m_scancodes[2] = 255;
        m_padMapping[1] = PCSX_GAMEPAD_BUTTON_INVALID;
        m_padMapping[2] = PCSX_GAMEPAD_BUTTON_INVALID;
    }

    // keyboard mappings
    m_scancodes[0] = m_settings.get<Keyboard_PadSelect>();     // SELECT
    m_scancodes[3] = m_settings.get<Keyboard_PadStart>();      // START
    m_scancodes[4] = m_settings.get<Keyboard_PadUp>();         // UP
    m_scancodes[5] = m_settings.get<Keyboard_PadRight>();      // RIGHT
    m_scancodes[6] = m_settings.get<Keyboard_PadDown>();       // DOWN
    m_scancodes[7] = m_settings.get<Keyboard_PadLeft>();       // LEFT
    m_scancodes[8] = m_settings.get<Keyboard_PadL2>();         // L2
    m_scancodes[9] = m_settings.get<Keyboard_PadR2>();         // R2
    m_scancodes[10] = m_settings.get<Keyboard_PadL1>();        // L1
    m_scancodes[11] = m_settings.get<Keyboard_PadR1>();        // R1
    m_scancodes[12] = m_settings.get<Keyboard_PadTriangle>();  // TRIANGLE
    m_scancodes[13] = m_settings.get<Keyboard_PadCircle>();    // CIRCLE
    m_scancodes[14] = m_settings.get<Keyboard_PadCross>();     // CROSS
    m_scancodes[15] = m_settings.get<Keyboard_PadSquare>();    // SQUARE

    // gamepad mappings
    m_padMapping[0] = m_settings.get<Controller_PadSelect>();     // SELECT
    m_padMapping[3] = m_settings.get<Controller_PadStart>();      // START
    m_padMapping[4] = m_settings.get<Controller_PadUp>();         // UP
    m_padMapping[5] = m_settings.get<Controller_PadRight>();      // RIGHT
    m_padMapping[6] = m_settings.get<Controller_PadDown>();       // DOWN
    m_padMapping[7] = m_settings.get<Controller_PadLeft>();       // LEFT
    m_padMapping[8] = m_settings.get<Controller_PadL2>();         // L2
    m_padMapping[9] = m_settings.get<Controller_PadR2>();         // R2
    m_padMapping[10] = m_settings.get<Controller_PadL1>();        // L1
    m_padMapping[11] = m_settings.get<Controller_PadR1>();        // R1
    m_padMapping[12] = m_settings.get<Controller_PadTriangle>();  // TRIANGLE
    m_padMapping[13] = m_settings.get<Controller_PadCircle>();    // CIRCLE
    m_padMapping[14] = m_settings.get<Controller_PadCross>();     // CROSS
    m_padMapping[15] = m_settings.get<Controller_PadSquare>();    // SQUARE
}

static constexpr float THRESHOLD = 0.85f;

// Certain buttons on controllers are actually axis that can be pressed, half-pressed, etc.
bool PadsImpl::Pad::isControllerButtonPressed(int button, const GamepadState& state) {
    int mapped = m_padMapping[button];
    switch (mapped) {
        case PCSX_GAMEPAD_BUTTON_LEFT_TRIGGER:
            return state.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] >= THRESHOLD;
        case PCSX_GAMEPAD_BUTTON_RIGHT_TRIGGER:
            return state.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] >= THRESHOLD;
        case PCSX_GAMEPAD_BUTTON_INVALID:
            return false;
        default:
            if (mapped < 0 || mapped >= SDL_GAMEPAD_BUTTON_COUNT) return false;
            return state.buttons[mapped];
    }
}

static constexpr float π(float fraction = 1.0f) { return fraction * M_PI; }

// Bits of the pad word.
static constexpr uint16_t c_padSelect = 1 << 0;
static constexpr uint16_t c_padStart = 1 << 3;
static constexpr uint16_t c_padUp = 1 << 4;
static constexpr uint16_t c_padRight = 1 << 5;
static constexpr uint16_t c_padDown = 1 << 6;
static constexpr uint16_t c_padLeft = 1 << 7;
static constexpr uint16_t c_padL2 = 1 << 8;
static constexpr uint16_t c_padR2 = 1 << 9;
static constexpr uint16_t c_padL1 = 1 << 10;
static constexpr uint16_t c_padR1 = 1 << 11;
static constexpr uint16_t c_padTriangle = 1 << 12;
static constexpr uint16_t c_padCircle = 1 << 13;
static constexpr uint16_t c_padCross = 1 << 14;
static constexpr uint16_t c_padSquare = 1 << 15;

// See https://traincontrollerdb.marcriera.cat/hardware/tech/console_controllers/ for the handle's encoding,
// and https://traincontrollerdb.marcriera.cat/hardware/tcpp20001/ for UP and DOWN.
uint16_t PCSX::Pads::denshaHandleWord(int position, uint16_t buttons) {
    // Power is on TRIANGLE, LEFT and RIGHT.
    static constexpr uint16_t c_powerN = c_padLeft | c_padRight;
    // Brake is on L1, L2, R1 and R2.
    static constexpr uint16_t c_released = c_padL2 | c_padR1 | c_padR2;
    static constexpr std::array<uint16_t, c_denshaLast + 1> c_handle = {
        c_powerN,                                 // EMERGENCY
        c_powerN | c_padL2 | c_padR1,             // B8
        c_powerN | c_padL1 | c_padL2 | c_padR1,   // B7
        c_powerN | c_padR2,                       // B6
        c_powerN | c_padL1 | c_padR2,             // B5
        c_powerN | c_padL2 | c_padR2,             // B4
        c_powerN | c_padL1 | c_padL2 | c_padR2,   // B3
        c_powerN | c_padR1 | c_padR2,             // B2
        c_powerN | c_padL1 | c_padR1 | c_padR2,   // B1
        c_powerN | c_released,                    // N
        c_padTriangle | c_padRight | c_released,  // P1
        c_padRight | c_released,                  // P2
        c_padTriangle | c_padLeft | c_released,   // P3
        c_padLeft | c_released,                   // P4
        c_padTriangle | c_released,               // P5
    };
    static constexpr uint16_t c_fromHost = c_padSelect | c_padStart | c_padSquare | c_padCross | c_padCircle;
    // UP and DOWN are always held, which is how games recognize the controller. A pressed button is 0.
    const uint16_t held = c_handle[position] | c_padUp | c_padDown;
    return (buttons | static_cast<uint16_t>(~c_fromHost)) & static_cast<uint16_t>(~held);
}

int PCSX::Pads::denshaPositionFromAxis(int16_t axis) {
    // The axis byte of each notch on the ZUIKI Mascon, https://traincontrollerdb.marcriera.cat/hardware/zkns001/
    static constexpr std::array<uint8_t, c_denshaLast + 1> c_notches = {
        0x00, 0x05, 0x13, 0x20, 0x2e, 0x3c, 0x49, 0x57, 0x65, 0x80, 0x9f, 0xb7, 0xce, 0xe6, 0xff,
    };
    const auto distance = [axis](uint8_t notch) { return std::abs(axis - (notch * 257 - 32768)); };
    const auto nearest = std::min_element(c_notches.begin(), c_notches.end(),
                                          [&](uint8_t a, uint8_t b) { return distance(a) < distance(b); });
    return static_cast<int>(nearest - c_notches.begin());
}

int PCSX::Pads::denshaStep(int position, uint16_t before, uint16_t now) {
    const uint16_t pressed = before & ~now;
    if (pressed & c_padUp) position--;
    if (pressed & c_padDown) position++;
    return std::clamp(position, c_denshaEmergency, c_denshaLast);
}

void PadsImpl::Pad::applyDensha(std::optional<int16_t> stick) {
    if (m_activeType != PadType::DenshaDeGo) return;
    const uint16_t buttons = m_data.buttonStatus & m_data.hostButtons & m_data.touchButtons;
    if (stick) {
        m_denshaPosition = denshaPositionFromAxis(*stick);
    } else {
        if (m_denshaFromStick || m_settings.get<SettingInputType>() == InputType::Controller) {
            m_denshaPosition = c_denshaNeutral;
        }
        m_denshaPosition = denshaStep(m_denshaPosition, m_denshaKeys, buttons);
    }
    m_denshaFromStick = stick.has_value();
    m_denshaKeys = buttons;
    m_data.buttonStatus = denshaHandleWord(m_denshaPosition, buttons);
}

// The gun's position goes where a pad has its sticks. It counts X in 8 MHz clocks from the horizontal sync and Y in
// lines from the vertical sync, so the picture's place in the video signal counts too, GP1(06h) and GP1(07h).
// Pointed elsewhere, or at a screen that is off, it answers 1 and 10.
void PadsImpl::Pad::applyGuncon() {
    if (m_activeType != PadType::Guncon) return;
    bool lit = false;
    float aimX = 0.0f, aimY = 0.0f;
    auto& shmDisplay = PCSX::g_emulator->m_shmDisplay;
    if (m_port >= 0 && shmDisplay && shmDisplay->hostInput()) {
        lit = shmDisplay->hostAim(m_port, aimX, aimY);
    } else if (PCSX::g_gui && PCSX::g_gui->isMouseOverOutput()) {
        const ImVec2 mouse = PCSX::g_gui->getMouseOnPicture();
        aimX = mouse.x;
        aimY = mouse.y;
        lit = aimX >= 0.0f && aimX < 1.0f && aimY >= 0.0f && aimY < 1.0f;
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) m_data.buttonStatus &= ~c_gunTrigger;
        if (ImGui::IsMouseDown(ImGuiMouseButton_Right)) m_data.buttonStatus &= ~c_gunA;
        if (ImGui::IsMouseDown(ImGuiMouseButton_Middle)) m_data.buttonStatus &= ~c_gunB;
    }
    auto& gpu = PCSX::g_emulator->m_gpu;
    uint16_t x = 1, y = 10;
    if (lit && !(gpu->readStatus() & (1 << 23))) {
        const auto& display = gpu->m_display;
        const bool pal = display.info.mode == PCSX::GPU::CtrlDisplayMode::VM_PAL;
        const double clocks = display.x1 + aimX * (display.x2 - display.x1);
        x = static_cast<uint16_t>(std::max(clocks, 0.0) * 8000000.0 / (pal ? 53203425.0 : 53693182.0));
        y = static_cast<uint16_t>(std::max(display.y1 + aimY * (display.y2 - display.y1), 0.0f));
    }
    m_data.rightJoyX = x & 0xff;
    m_data.rightJoyY = x >> 8;
    m_data.leftJoyX = y & 0xff;
    m_data.leftJoyY = y >> 8;
}

uint16_t PadsImpl::Pad::guestButtons() const {
    const uint16_t buttons = m_data.buttonStatus & m_data.overrides;
    // applyDensha has already turned these into the handle and its buttons.
    if (m_activeType == PadType::DenshaDeGo) return buttons;
    return buttons & m_data.hostButtons & m_data.touchButtons;
}

void PadsImpl::Pad::getButtons() {
    PadData& pad = m_data;
    if (!m_settings.get<SettingConnected>() && !m_hostConnected) {
        pad.buttonStatus = 0xffff;
        pad.leftJoyX = pad.rightJoyX = pad.leftJoyY = pad.rightJoyY = 0x80;
        applyRumble(false);  // an unplugged pad is a silent one
        return;
    }

    GamepadState state{};
    bool hasPad = false;
    const auto& inputType = m_settings.get<SettingInputType>();

    auto getKeyboardButtons = [this]() -> uint16_t {
        if (!ImGui::GetCurrentContext()) return 0xffff;
        // Don't feed host keys into the emulated pad while ImGui text fields
        // own the keyboard (typing in the UI would otherwise hit in-game).
        if (ImGui::GetIO().WantTextInput) return 0xffff;
        uint16_t result = 0;
        for (unsigned i = 0; i < 16; i++) result |= s_pads->isKeyDown(m_scancodes[i]) << i;
        return result ^ 0xffff;  // Controls are inverted, so 0 = pressed
    };

    if (inputType == InputType::Keyboard) {
        pad.buttonStatus = getKeyboardButtons();
        pad.leftJoyX = pad.rightJoyX = pad.leftJoyY = pad.rightJoyY = 0x80;
        applyDensha(std::nullopt);
        applyGuncon();
        return;
    }

    // GUI: gui.cc's PollEvent loop drains ADDED/REMOVED and rescans.
    // Non-GUI has no event loop (and no ImGui context), so pump and claim
    // those events here - including when m_gamepad is null (first plug /
    // reconnect). UpdateGamepads keeps open-pad button/axis state current.
    if (!ImGui::GetCurrentContext()) {
        SDL_PumpEvents();
        SDL_Event scratch[16];
        if (SDL_PeepEvents(scratch, 16, SDL_GETEVENT, SDL_EVENT_GAMEPAD_ADDED, SDL_EVENT_GAMEPAD_REMOVED) > 0) {
            s_pads->rescanGamepads();
        }
    }
    SDL_UpdateGamepads();

    if (m_gamepad && !SDL_GamepadConnected(m_gamepad)) {
        const SDL_JoystickID jid = SDL_GetGamepadID(m_gamepad);
        PCSX::g_system->printf("Gamepad error: joystick id %u disconnected, rescanning\n", static_cast<unsigned>(jid));
        // Defense if REMOVED was missed; rescan+map refreshes m_gamepad.
        s_pads->rescanGamepads();
    }

    // Push the motor state the last read command asked for. This runs here, once per
    // poll and right after the pump, because SDL needs the pump to service an effect
    // and because poll() sees the motor bytes one at a time -- doing it there would
    // hand SDL half-updated pairs.
    applyRumble(false);

    if (m_gamepad && SDL_GamepadConnected(m_gamepad)) {
        for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; i++) {
            state.buttons[i] = SDL_GetGamepadButton(m_gamepad, static_cast<SDL_GamepadButton>(i));
        }
        // SDL reports axes as int16_t [-32768, 32767]. Triggers are signed but
        // only ever positive in practice. Normalize to [-1, 1] to match the
        // shape the rest of this code was built around.
        for (int i = 0; i < SDL_GAMEPAD_AXIS_COUNT; i++) {
            int16_t raw = SDL_GetGamepadAxis(m_gamepad, static_cast<SDL_GamepadAxis>(i));
            state.axes[i] = raw < 0 ? raw / 32768.0f : raw / 32767.0f;
        }
        hasPad = true;
    }

    if (!hasPad) {
        if (inputType == InputType::Auto) {
            pad.buttonStatus = getKeyboardButtons();
        } else {
            pad.buttonStatus = 0xffff;
        }

        pad.leftJoyX = pad.rightJoyX = pad.leftJoyY = pad.rightJoyY = 0x80;
        applyDensha(std::nullopt);
        applyGuncon();
        return;
    }

    bool buttons[16];
    for (unsigned i = 0; i < 16; i++) {
        buttons[i] = isControllerButtonPressed(i, state);
    }

    // For digital gamepads, make the PS1 dpad controllable with our gamepad's left analog stick
    if (m_activeType == PadType::Digital) {
        float x = state.axes[SDL_GAMEPAD_AXIS_LEFTX];
        float y = -state.axes[SDL_GAMEPAD_AXIS_LEFTY];
        float ds = x * x + y * y;
        if (ds >= THRESHOLD * THRESHOLD) {
            float d = std::sqrt(ds);
            x /= d;
            y /= d;
            float a = 0;
            if ((x * x) > (y * y)) {
                a = std::acos(x);
                if (y < 0) {
                    a = π(2.0f) - a;
                }
            } else {
                a = std::asin(y);
                if (x < 0) {
                    a = π() - a;
                } else if (y < 0) {
                    a = π(2.0f) + a;
                }
            }
            if ((a < π(2.5f / 8.0f)) || (a >= π(13.5f / 8.0f))) {
                // right
                buttons[5] = true;
            }
            if ((π(1.5f / 8.0f) <= a) && (a < π(6.5f / 8.0f))) {
                // up
                buttons[4] = true;
            }
            if ((π(5.5f / 8.0f) <= a) && (a < π(10.5f / 8.0f))) {
                // left
                buttons[7] = true;
            }
            if ((π(9.5f / 8.0f) <= a) && (a < π(14.5f / 8.0f))) {
                // down
                buttons[6] = true;
            }
        }
    } else if (m_activeType == PadType::Analog) {
        // Normalize an axis from (-1, 1) to (0, 255) with 128 = center
        const auto axisToUint8 = [](float axis) {
            constexpr float scale = 1.3f;
            const float scaledValue = std::clamp<float>(axis * scale, -1.0f, 1.0f);
            return (uint8_t)(std::clamp<float>(std::round(((scaledValue + 1.0f) / 2.0f) * 255.0f), 0.0f, 255.0f));
        };
        pad.leftJoyX = axisToUint8(state.axes[SDL_GAMEPAD_AXIS_LEFTX]);
        pad.leftJoyY = axisToUint8(state.axes[SDL_GAMEPAD_AXIS_LEFTY]);
        pad.rightJoyX = axisToUint8(state.axes[SDL_GAMEPAD_AXIS_RIGHTX]);
        pad.rightJoyY = axisToUint8(state.axes[SDL_GAMEPAD_AXIS_RIGHTY]);
    }

    uint16_t result = 0;
    for (unsigned i = 0; i < 16; i++) result |= buttons[i] << i;

    pad.buttonStatus = result ^ 0xffff;  // Controls are inverted, so 0 = pressed
    applyDensha(SDL_GetGamepadAxis(m_gamepad, SDL_GAMEPAD_AXIS_LEFTY));
    applyGuncon();
}

bool PadsImpl::hasMultitap(Port port) {
    int index = magic_enum::enum_integer(port);
    auto& shmDisplay = PCSX::g_emulator->m_shmDisplay;
    return m_pads[index].m_settings.get<SettingMultitap>() || (shmDisplay && shmDisplay->hostMultitap(index));
}

bool PadsImpl::startPoll(Port port, uint8_t address, uint8_t& reply) {
    int index = magic_enum::enum_integer(port);
    auto& shmDisplay = PCSX::g_emulator->m_shmDisplay;
    Pad& pad = m_pads[index];
    Multitap& tap = m_taps[index];

    const int hostDevice = shmDisplay ? shmDisplay->hostDevice(index) : -1;
    pad.m_activeType = hostDevice >= 0 ? static_cast<PadType>(hostDevice) : pad.m_type;

    // A device the host picks is plugged in, whatever the port's Connected setting says.
    const bool connected = pad.isControllerConnected() || hostDevice >= 0;
    pad.m_hostConnected = hostDevice >= 0;
    // Nothing is held on a pad which is not there, whatever it sampled before it was unplugged.
    if (!connected) pad.m_data.buttonStatus = pad.m_data.hostButtons = 0xffff;

    tap.present = hasMultitap(port);
    if (!tap.present) {
        if (address != 1 || !connected) return false;
        pad.m_data.hostButtons = shmDisplay ? shmDisplay->hostPad(index) : 0xffff;
        pad.getButtons();
        reply = pad.startPoll();
        return true;
    }

    if (address < 1 || address > 4) return false;
    tap.connected[0] = connected;
    if (tap.connected[0]) {
        pad.m_data.hostButtons = shmDisplay ? shmDisplay->hostPad(index) : 0xffff;
        pad.getButtons();
    }
    for (unsigned slot = 1; slot < 4; slot++) {
        uint16_t buttons = 0xffff;
        const bool host = shmDisplay && shmDisplay->hostSlotPad(index, slot, buttons);
        Pad& slotPad = tap.slots[slot - 1];
        slotPad.m_hostConnected = host;
        slotPad.m_data.hostButtons = buttons;
        if (slotPad.isControllerConnected()) {
            slotPad.m_activeType = slotPad.m_type;
            slotPad.getButtons();
            tap.connected[slot] = true;
        } else {
            slotPad.m_activeType = PadType::Digital;
            slotPad.m_data.buttonStatus = 0xffff;
            tap.connected[slot] = host;
        }
    }
    tap.byte = 0;
    tap.command = 0;
    tap.slotAnswering = false;

    // "Below LONG response is activated by sending "01h" as third command byte; observe that sending that
    // byte does NOT affect the current response. Instead, it does request that the NEXT command shall
    // return special data". The request is made on slot A, so it is the next slot A access that is long.
    tap.longRead = address == 1 && tap.request;
    // Measured with one tap and a neGcon in slot A: a long read right after a long read in which the host
    // did not send 42h at the start of slot A's block is the "Garbage response", "the multitap returns ONLY
    // four bytes, like so: Hiz,80h,5Ah,LSB". It still takes REQ, and its own slot A byte counts the same
    // way, so it repeats; any other access ends it.
    tap.garbage = tap.longRead && tap.stale;
    tap.stale = false;
    if (tap.longRead) {
        // The tap answers the long read on its own, even when slot A is empty.
        reply = 0xff;
        return true;
    }

    // "receive data from pad number "n" (1..4)", and an empty slot does not answer: "if controller Slot A
    // is empty then the Slot A access aborts after the FIRST byte".
    tap.slot = address - 1;
    if (!tap.connected[tap.slot]) return false;
    reply = tapSlot(index, tap.slot).startPoll();
    return true;
}

uint8_t PadsImpl::poll(uint8_t value, Port port, uint32_t& padState) {
    int index = magic_enum::enum_integer(port);
    Multitap& tap = m_taps[index];
    if (!tap.present) return m_pads[index].poll(value, padState);
    if (tap.longRead) return pollLong(tap, index, value, padState);

    // A single slot: the tap passes the bytes through, and only looks at the third byte of a slot A read
    // for the long read request.
    const unsigned byte = tap.byte++;
    if (byte == 0) tap.command = value;
    if (byte == 1 && tap.slot == 0 && tap.command == magic_enum::enum_integer(PadCommands::Read)) {
        tap.request = value & 1;
    }
    return tapSlot(index, tap.slot).poll(value, padState);
}

// The long read, after the address byte:
//   "Halfword 0      --> Controller ID for MultiTap (5A80h=Multitap)
//    Halfword 1..4   --> Player A (Controller ID, Buttons, Analog Inputs, if any)
//    Halfword 5..8   --> Player B (Controller ID, Buttons, Analog Inputs, if any)
//    Halfword 9..12  --> Player C (Controller ID, Buttons, Analog Inputs, if any)
//    Halfword 13..16 --> Player D (Controller ID, Buttons, Analog Inputs, if any)"
//   "the Multitap is always sending 4 halfwords per slot (padded with FFFFh values for devices like Digital
//    Joypads and Mice; which do use less than 4 halfwords); for empty slots it's padding all 4 halfwords
//    with FFFFh."
// Each slot's pad is read as the host's bytes reach its block, with a 42h read command whatever the host
// sends in that position, and the host's following bytes passed on, so a pad's motor bytes still arrive.
// What the host sends at the start of slot A's block decides whether the next long read is garbage, see
// startPoll; a garbage one ends on slot A's id.
uint8_t PadsImpl::pollLong(Multitap& tap, int port, uint8_t value, uint32_t& padState) {
    const unsigned byte = tap.byte++;
    if (byte == 0) {
        tap.command = value;
        return 0x80;
    }
    if (byte == 1) {
        const bool read = tap.command == magic_enum::enum_integer(PadCommands::Read);
        if (read) tap.request = value & 1;
        // With no pad in any slot the tap only sends its id, and so does it for a command it does not know.
        if (!read || !(tap.connected[0] || tap.connected[1] || tap.connected[2] || tap.connected[3])) {
            padState = PAD_STATE_BAD_COMMAND;
        }
        return 0x5a;
    }
    const unsigned slot = (byte - 2) / 8;
    const unsigned position = (byte - 2) % 8;
    if (slot >= 4) return 0xff;
    Pad& pad = tapSlot(port, slot);
    if (position == 0) {
        if (slot == 0) {
            tap.stale = value != 0x42;
            // No ACK after this byte.
            if (tap.garbage) padState = PAD_STATE_BAD_COMMAND;
        }
        tap.slotAnswering = false;
        if (!tap.connected[slot]) return 0xff;
        pad.startPoll();
        uint32_t slotState = PAD_STATE_READ_DATA;
        const uint8_t id = pad.poll(magic_enum::enum_integer(PadCommands::Read), slotState);
        tap.slotAnswering = slotState != PAD_STATE_BAD_COMMAND;
        return tap.slotAnswering ? id : 0xff;
    }
    if (!tap.slotAnswering) return 0xff;
    uint32_t slotState = PAD_STATE_READ_DATA;
    return pad.poll(value, slotState);
}

uint8_t PadsImpl::Pad::poll(uint8_t value, uint32_t& padState) {
    if (m_currentByte == 0) {
        m_cmd = value;
        m_currentByte = 1;

        if (m_cmd == magic_enum::enum_integer(PadCommands::Read)) {
            return read();
        } else if (m_activeType == PadType::Analog) {
            return doDualshockCommand(padState);
        } else {
            PCSX::g_system->log(PCSX::LogClass::SIO0, _("Unknown command for pad: %02X\n"), value);
            m_cmd = magic_enum::enum_integer(PadCommands::Idle);
            m_bufferLen = 0;
            padState = PAD_STATE_BAD_COMMAND;  // Tell the SIO class we're in an invalid state
            // A GunCon's id goes out all the same.
            return m_activeType == PadType::Guncon ? 0x63 : 0xff;
        }
    } else if (m_currentByte >= m_bufferLen) {
        return 0xff;
    } else if (m_currentByte >= 2 && m_currentByte <= 7 && m_cmd == magic_enum::enum_integer(PadCommands::Read) &&
               m_activeType == PadType::Analog) {
        // Motor bytes of the read command: the 4th..9th byte of the transfer. read()
        // has already filled the reply buffer, so these are pure input, and what they
        // mean is whatever command 4Dh last said they mean.
        const unsigned slot = m_currentByte - 2;
        if (m_configCommandsUsed) {
            switch (m_motorMapping[slot]) {
                case 0x00:
                    m_motorSmall = value & 1;
                    break;
                case 0x01:
                    m_motorLarge = value;
                    break;
            }
        } else if (slot == 0) {
            // Old one-motor method, still live until config commands are used: xx has
            // to be 40h..7Fh and yy has to have bit0 set. Latch xx, decide on yy.
            m_oldMethodLatch = value;
        } else if (slot == 1) {
            m_motorSmall = (((m_oldMethodLatch & 0xc0) == 0x40) && (value & 1)) ? 1 : 0;
        }
    } else if (m_currentByte >= 2 && m_currentByte <= 7 && m_configMode &&
               m_cmd == magic_enum::enum_integer(PadCommands::UnlockRumble)) {
        // 4Dh replies with the OLD mapping and installs the new one.
        // doDualshockCommand() already copied the old mapping into the reply buffer,
        // so overwriting it here cannot disturb what we send back.
        m_motorMapping[m_currentByte - 2] = value;
    } else if (m_currentByte == 2 && m_activeType == PadType::Analog) {
        switch (m_cmd) {
            case magic_enum::enum_integer(PadCommands::SetConfigMode):
                m_configMode = value == 1;
                if (m_configMode) m_configCommandsUsed = true;
                break;
            case magic_enum::enum_integer(PadCommands::SetAnalogMode):
                m_analogMode = value == 1;
                break;
            case magic_enum::enum_integer(PadCommands::Unknown46):
                if (value == 0) {
                    m_buf[4] = 0x01;
                    m_buf[5] = 0x02;
                    m_buf[6] = 0x00;
                    m_buf[7] = 0x0A;
                } else if (value == 1) {
                    m_buf[4] = 0x01;
                    m_buf[5] = 0x01;
                    m_buf[6] = 0x01;
                    m_buf[7] = 0x14;
                }
                break;
            case magic_enum::enum_integer(PadCommands::Unknown47):
                if (value != 0) {
                    m_buf[4] = 0;
                    m_buf[5] = 0;
                    m_buf[6] = 0;
                    m_buf[7] = 0;
                }
                break;
            case magic_enum::enum_integer(PadCommands::Unknown4C):
                if (value == 0) {
                    m_buf[5] = 0x04;
                } else if (value == 1) {
                    m_buf[5] = 0x07;
                }
                break;
        }
    }

    return m_buf[m_currentByte++];
}

uint8_t PadsImpl::Pad::doDualshockCommand(uint32_t& padState) {
    m_bufferLen = 8;

    if (m_cmd == magic_enum::enum_integer(PadCommands::SetConfigMode)) {
        if (m_configMode) {  // The config mode version of this command does not reply with pad data
            static constexpr uint8_t reply[] = {0x00, 0x5a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
            std::memcpy(m_buf, reply, 8);
            return 0xf3;
        } else {
            return read();
        }
    } else if (m_cmd == magic_enum::enum_integer(PadCommands::GetAnalogMode) && m_configMode) {
        static uint8_t reply[] = {0x00, 0x5a, 0x01, 0x02, 0x00, 0x02, 0x01, 0x00};

        reply[4] = m_analogMode ? 1 : 0;
        std::memcpy(m_buf, reply, 8);
        return 0xf3;
    } else if (m_cmd == magic_enum::enum_integer(PadCommands::UnlockRumble) && m_configMode) {
        // 4Dh returns the mapping that was in effect before this command; poll() swaps
        // in the new one byte by byte as the rest of the transfer arrives.
        m_buf[0] = 0x00;
        m_buf[1] = 0x5a;
        std::memcpy(m_buf + 2, m_motorMapping, 6);
        return 0xf3;
    } else if (m_cmd == magic_enum::enum_integer(PadCommands::SetAnalogMode) && m_configMode) {
        static uint8_t reply[] = {0x00, 0x5a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

        std::memcpy(m_buf, reply, 8);
        return 0xf3;
    } else if (m_cmd == magic_enum::enum_integer(PadCommands::Unknown46) && m_configMode) {
        static uint8_t reply[] = {0x00, 0x5a, 0x00, 0x00, 0x01, 0x02, 0x00, 0x0a};

        std::memcpy(m_buf, reply, 8);
        return 0xf3;
    } else if (m_cmd == magic_enum::enum_integer(PadCommands::Unknown47) && m_configMode) {
        static uint8_t reply[] = {0x00, 0x5a, 0x00, 0x00, 0x02, 0x00, 0x01, 0x00};

        std::memcpy(m_buf, reply, 8);
        return 0xf3;
    } else if (m_cmd == magic_enum::enum_integer(PadCommands::Unknown4C) && m_configMode) {
        static uint8_t reply[] = {0x00, 0x5a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

        std::memcpy(m_buf, reply, 8);
        return 0xf3;
    } else {
        PCSX::g_system->log(PCSX::LogClass::SIO0, _("Unknown command for pad: %02X\n"), static_cast<uint8_t>(m_cmd));
        m_cmd = magic_enum::enum_integer(PadCommands::Idle);
        m_bufferLen = 0;
        padState = PAD_STATE_BAD_COMMAND;  // Tell the SIO class we're in an invalid state
        return 0xff;
    }
}

uint8_t PadsImpl::Pad::startPoll() {
    m_currentByte = 0;
    return 0xff;
}

uint8_t PadsImpl::Pad::read() {
    const PadData& pad = m_data;
    uint16_t buttonStatus = guestButtons();
    if (!m_settings.get<SettingConnected>() && !m_hostConnected) {
        m_bufferLen = 0;
        return 0xff;
    }

    switch (m_activeType) {
        case PadType::Mouse: {
            auto& shmDisplay = PCSX::g_emulator->m_shmDisplay;
            if (m_port >= 0 && shmDisplay && shmDisplay->hostInput()) {
                // The host's own buttons and motion counts, with no sensitivity scaling.
                int8_t deltaX, deltaY;
                uint32_t buttons;
                shmDisplay->hostMouse(m_port, deltaX, deltaY, buttons);
                const int leftClick = (buttons & 1) ? 0 : 1;
                const int rightClick = (buttons & 2) ? 0 : 1;
                m_mousepar[3] = 0xf0 | (leftClick << 3) | (rightClick << 2);
                m_mousepar[4] = deltaX;
                m_mousepar[5] = deltaY;
                memcpy(m_buf, m_mousepar, 6);
                m_bufferLen = 6;
                return 0x12;
            }
            // Without a GUI there is no host mouse: nothing pressed, no motion.
            const bool hasMouse = ImGui::GetCurrentContext();
            const int leftClick = hasMouse && ImGui::IsMouseDown(ImGuiMouseButton_Left) ? 0 : 1;
            const int rightClick = hasMouse && ImGui::IsMouseDown(ImGuiMouseButton_Right) ? 0 : 1;
            ImVec2 motion;
            if (hasMouse) motion = PCSX::g_gui ? PCSX::g_gui->getMouseMotion() : ImGui::GetIO().MouseDelta;
            const float scaleX = m_settings.get<SettingMouseSensitivityX>();
            const float scaleY = m_settings.get<SettingMouseSensitivityY>();

            const float deltaX = motion.x * scaleX;
            const float deltaY = motion.y * scaleY;

            // The top 4 bits are always set to 1, the low 2 bits seem to always be set to 0.
            // Left/right click are inverted in the response byte, ie 0 = pressed
            m_mousepar[3] = 0xf0 | (leftClick << 3) | (rightClick << 2);
            m_mousepar[4] = (int8_t)std::clamp<float>(deltaX, -128.f, 127.f);
            m_mousepar[5] = (int8_t)std::clamp<float>(deltaY, -128.f, 127.f);

            memcpy(m_buf, m_mousepar, 6);
            m_bufferLen = 6;
            return 0x12;
            break;
        }

        case PadType::Negcon:  // npc101/npc104(slph00001/slph00069)
            m_analogpar[0] = 0x23;
            m_analogpar[2] = buttonStatus & 0xff;
            m_analogpar[3] = buttonStatus >> 8;
            m_analogpar[4] = pad.rightJoyX;
            m_analogpar[5] = pad.rightJoyY;
            m_analogpar[6] = pad.leftJoyX;
            m_analogpar[7] = pad.leftJoyY;

            memcpy(m_buf, m_analogpar, 8);
            m_bufferLen = 8;
            return 0x23;
            break;
        case PadType::Guncon:  // npc103; applyGuncon puts the position in the sticks' bytes
            m_analogpar[0] = 0x63;
            buttonStatus |= ~(c_gunTrigger | c_gunA | c_gunB);
            m_analogpar[2] = buttonStatus & 0xff;
            m_analogpar[3] = buttonStatus >> 8;
            m_analogpar[4] = pad.rightJoyX;
            m_analogpar[5] = pad.rightJoyY;
            m_analogpar[6] = pad.leftJoyX;
            m_analogpar[7] = pad.leftJoyY;

            memcpy(m_buf, m_analogpar, 8);
            m_bufferLen = 8;
            return 0x63;
        case PadType::Analog:  // scph1110, scph1150
            if (m_analogMode || m_configMode) {
                m_analogpar[0] = 0x73;
                m_analogpar[2] = buttonStatus & 0xff;
                m_analogpar[3] = buttonStatus >> 8;
                m_analogpar[4] = pad.rightJoyX;
                m_analogpar[5] = pad.rightJoyY;
                m_analogpar[6] = pad.leftJoyX;
                m_analogpar[7] = pad.leftJoyY;

                memcpy(m_buf, m_analogpar, 8);
                if (m_analogButtonUsed && !m_configMode) m_buf[1] = 0x00;
                m_bufferLen = 8;
                return m_configMode ? 0xf3 : 0x73;
            }
            [[fallthrough]];
        case PadType::Digital:
        default:
            m_stdpar[2] = buttonStatus & 0xff;
            m_stdpar[3] = buttonStatus >> 8;

            memcpy(m_buf, m_stdpar, 4);
            if (m_analogButtonUsed && m_activeType == PadType::Analog) m_buf[1] = 0x00;
            m_bufferLen = 4;
            return 0x41;
            break;
    }
}

// Bindings are physical keys, so they're looked up by scancode. An ImGuiKey is the letter on the user's layout.
bool PadsImpl::isKeyDown(int scancode) {
    if (scancode <= SDL_SCANCODE_UNKNOWN || scancode >= SDL_SCANCODE_COUNT) return false;
    if (SDL_GetKeyboardState(nullptr)[scancode]) return true;
    // A key pressed and released between two frames still counts for the frame after it.
    return m_keyPressFrame[scancode] >= 0 && ImGui::GetFrameCount() <= m_keyPressFrame[scancode] + 1;
}

void PadsImpl::analogKeyReleased(int scancode) {
    if (scancode == std::exchange(m_keyJustBound, SDL_SCANCODE_UNKNOWN)) return;
    if (ImGui::GetCurrentContext() && ImGui::GetIO().WantTextInput) return;
    for (unsigned i = 0; i < c_allPads; i++) {
        auto& pad = padAt(i);
        if (pad.m_type == PadType::Analog && pad.m_settings.get<Keyboard_AnalogMode>() == scancode) {
            pad.setAnalogFromButton(!pad.m_analogMode);
        }
    }
}

bool PadsImpl::configure(PCSX::GUI* gui) {
    if (!m_showCfg) {
        return false;
    }

    if (!m_saveBindingsDialog) {
        auto& favorites = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingOpenDialogFavorites>().value;
        m_saveBindingsDialog.emplace(l_("Save bindings"), favorites);
        m_loadBindingsDialog.emplace(l_("Load bindings"), favorites);
    }

    ImGui::SetNextWindowPos(ImVec2(70, 90), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(350, 500), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(_("Pad configuration"), &m_showCfg)) {
        ImGui::End();
        return false;
    }

    static std::function<const char*()> const c_padNames[c_allPads] = {
        l_("Pad 1"),         l_("Pad 2"),         l_("Pad 1, slot B"), l_("Pad 1, slot C"),
        l_("Pad 1, slot D"), l_("Pad 2, slot B"), l_("Pad 2, slot C"), l_("Pad 2, slot D"),
    };

    if (ImGui::Button(_("Rescan gamepads"))) {
        // Only the host side restarts. The emulated pads keep their protocol state,
        // so a game that set up its motors with 4Dh at boot keeps rumbling.
        for (auto& g : m_gamepads) {
            if (g) {
                SDL_RumbleGamepad(g, 0, 0, 0);
                SDL_CloseGamepad(g);
                g = nullptr;
            }
        }
        SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
            PCSX::g_system->log(PCSX::LogClass::UI, "SDL_InitSubSystem(SDL_INIT_GAMEPAD) failed: %s\n", SDL_GetError());
        }
        scanGamepads();
        map();
    }

    bool changed = false;
    changed |= ImGui::Checkbox(_("Use raw input for mouse"), &gui->isRawMouseMotionEnabled());
    PCSX::ImGuiHelpers::ShowHelpMarker(
        _("When enabled, the cursor will be hidden and captured when the emulator is running. This is useful for games "
          "that require mouse input."));
    changed |= ImGui::Checkbox(_("Allow mouse capture toggle"), &gui->allowMouseCaptureToggle());
    PCSX::ImGuiHelpers::ShowHelpMarker(_("When enabled, pressing CTRL+ALT will toggle raw mouse input."));

    // The slots of a tap are only there while it is plugged in.
    const auto isThere = [this](unsigned pad) {
        return slotOf(pad) == 0 || hasMultitap(static_cast<Port>(portOf(pad)));
    };
    if (!isThere(m_selectedPadForConfig)) {
        padAt(m_selectedPadForConfig).m_buttonToWait = -1;
        m_selectedPadForConfig = portOf(m_selectedPadForConfig);
    }
    if (ImGui::BeginCombo(_("Pad"), c_padNames[m_selectedPadForConfig]())) {
        for (const unsigned i : {0, 2, 3, 4, 1, 5, 6, 7}) {
            if (!isThere(i)) continue;
            if (ImGui::Selectable(c_padNames[i](), m_selectedPadForConfig == i)) {
                m_selectedPadForConfig = i;
            }
        }
        ImGui::EndCombo();
    }

    if (ImGui::Button(_("Set defaults"))) {
        changed = true;
        padAt(m_selectedPadForConfig).setDefaults(m_selectedPadForConfig == 0);
    }
    // The dialogs take a file name from the keyboard, which a button waiting for its key would grab.
    ImGui::SameLine();
    if (ImGui::Button(_("Save bindings..."))) {
        padAt(m_selectedPadForConfig).m_buttonToWait = -1;
        m_padForDialog = m_selectedPadForConfig;
        m_saveBindingsDialog->openDialog();
    }
    ImGui::SameLine();
    if (ImGui::Button(_("Load bindings..."))) {
        padAt(m_selectedPadForConfig).m_buttonToWait = -1;
        m_padForDialog = m_selectedPadForConfig;
        m_loadBindingsDialog->openDialog();
    }

    changed |= padAt(m_selectedPadForConfig).configure();
    ImGui::End();

    if (m_saveBindingsDialog->draw() && !m_saveBindingsDialog->selected().empty()) {
        saveBindings(gui, m_saveBindingsDialog->selected()[0]);
    }
    if (m_loadBindingsDialog->draw() && !m_loadBindingsDialog->selected().empty()) {
        changed |= loadBindings(gui, m_loadBindingsDialog->selected()[0]);
    }
    return changed;
}

void PadsImpl::saveBindings(PCSX::GUI* gui, std::filesystem::path path) {
    if (path.extension().empty()) path += ".json";
    const auto text = PCSX::Pads::getBindings(padAt(m_padForDialog).getCfg()).dump(4) + "\n";
    auto* output = new PCSX::PosixFile(path, PCSX::FileOps::TRUNCATE);
    PCSX::IO<PCSX::File> file(output);
    // The text is still in a buffer after the write, so only closing tells whether it got to the disk.
    if (file->failed() || (file->write(text.data(), text.size()) != text.size()) || (output->closeChecked() != 0)) {
        gui->addNotice(_("Unable to write the bindings."), PCSX::GUI::NoticeKind::Error);
    }
}

bool PadsImpl::loadBindings(PCSX::GUI* gui, const std::filesystem::path& path) {
    auto& pad = padAt(m_padForDialog);
    json cfg = pad.getCfg();
    bool success = false;
    // The dialog lets a directory through. A larger file isn't one of ours, and would only be read to be refused.
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec) && std::filesystem::file_size(path, ec) <= 65536 && !ec) {
        PCSX::IO<PCSX::File> file(new PCSX::PosixFile(path));
        if (!file->failed()) {
            const auto text = file->readString(file->size());
            success = PCSX::Pads::applyBindings(cfg, json::parse(text, nullptr, false));
        }
    }
    if (success) {
        pad.setCfg(cfg);
    } else {
        gui->addNotice(_("This isn't a pad bindings file."), PCSX::GUI::NoticeKind::Error);
    }
    return success;
}

// The common navigation keys get localized labels. The others are named after what the key types on the
// user's layout, or after its place on a US keyboard when that is empty or in a script the fonts lack.
static std::string sdlScancodeToString(int scancode) {
    switch (scancode) {
        case SDL_SCANCODE_UP:
            return _("Keyboard Up");
        case SDL_SCANCODE_RIGHT:
            return _("Keyboard Right");
        case SDL_SCANCODE_DOWN:
            return _("Keyboard Down");
        case SDL_SCANCODE_LEFT:
            return _("Keyboard Left");
        case SDL_SCANCODE_BACKSPACE:
            return _("Keyboard Backspace");
        case SDL_SCANCODE_RETURN:
            return _("Keyboard Enter");
        case SDL_SCANCODE_SPACE:
            return _("Keyboard Space");
        case SDL_SCANCODE_ESCAPE:
            return _("Keyboard Escape");
        case SDL_SCANCODE_UNKNOWN:
            return _("Unbound");
    };

    const auto code = static_cast<SDL_Scancode>(scancode);
    const SDL_Keycode key = SDL_GetKeyFromScancode(code, SDL_KMOD_NONE, false);
    const char* keyName = (key < 0x530 || (key & SDLK_SCANCODE_MASK)) ? SDL_GetKeyName(key) : nullptr;
    if (!keyName || keyName[0] == '\0') keyName = SDL_GetScancodeName(code);
    if (!keyName || keyName[0] == '\0') {
        return fmt::format(f_("Unknown keyboard key {}"), scancode);
    }

    auto str = std::string(keyName);
    if ((str[0] >= 'a') && (str[0] <= 'z')) str[0] = toupper(str[0]);
    return fmt::format(f_("Keyboard {}"), str);
}

void PadsImpl::Pad::keyboardEvent(const PCSX::Events::Keyboard& event) {
    if (m_buttonToWait == -1) {
        return;
    }
    // Bindings are stored as SDL_Scancode values, like the SDL_SCANCODE_* setting defaults.
    // event.key is an SDL_Keycode (layout-aware codepoint); event.scancode is
    // the layout-independent physical-key id we actually want.
    getButtonFromGUIIndex(m_buttonToWait) = event.scancode;
    m_buttonToWait = -1;
    m_changed = true;
    map();
}

bool PadsImpl::Pad::configure() {
    static std::function<const char*()> const c_inputDevices[] = {
        l_("Auto"),
        l_("Controller"),
        l_("Keyboard"),
    };
    static std::function<const char*()> const c_buttonNames[] = {
        []() { return "╳"; },
        []() { return "□"; },
        []() { return "△"; },
        []() { return "◯"; },
        lC_("Controller button", "Select"),
        lC_("Controller button", "Start"),
        []() { return "L1"; },
        []() { return "R1"; },
        []() { return "L2"; },
        []() { return "R2"; },
        []() { return "L3"; },
        []() { return "R3"; },
        l_("Analog Mode"),
    };
    static std::function<const char*()> const c_dpadDirections[] = {
        []() { return "↑"; },
        []() { return "→"; },
        []() { return "↓"; },
        []() { return "←"; },
    };
    static std::function<const char*()> const c_controllerTypes[] = {
        l_("Digital"), l_("Analog"),        l_("Mouse"), l_("Negcon (Unimplemented)"), l_("Gun (Unimplemented)"),
        l_("GunCon"),  l_("Densha de GO!"),
    };

    bool changed = false;
    if (ImGui::Checkbox(_("Connected"), &m_settings.get<SettingConnected>().value)) {
        changed = true;
        reset();  // Reset pad state when unplugging/replugging pad
    }

    if (m_type != PadType::Analog) {
        ImGui::BeginDisabled();
    }

    bool analogMode = m_analogMode;
    if (ImGui::Checkbox(_("Analog mode"), &analogMode)) setAnalogFromButton(analogMode);

    if (m_type != PadType::Analog) {
        ImGui::EndDisabled();
    }

    {
        const bool capable = gamepadHasRumble(m_gamepad);
        if (!capable) ImGui::BeginDisabled();
        if (ImGui::Checkbox(_("Rumble"), &m_settings.get<SettingRumble>().value)) changed = true;
        if (!capable) {
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextUnformatted(_("(no motors on this gamepad)"));
        }
    }

    {
        const char* currentType = c_controllerTypes[static_cast<int>(m_type)]();
        if (ImGui::BeginCombo(_("Controller Type"), currentType)) {
            for (auto type :
                 {PadType::Digital, PadType::Analog, PadType::Mouse, PadType::Guncon, PadType::DenshaDeGo}) {
                if (ImGui::Selectable(c_controllerTypes[static_cast<int>(type)]())) {
                    changed = true;
                    m_type = type;
                    m_settings.get<SettingDeviceType>().value = m_type;
                    reset();  // Reset pad state when changing pad type
                    map();
                }
            }
            ImGui::EndCombo();
        }
        if (m_port >= 0) {
            if (ImGui::Checkbox(_("Multitap"), &m_settings.get<SettingMultitap>().value)) changed = true;
            PCSX::ImGuiHelpers::ShowHelpMarker(
                _("Plugs a multitap into this port, with this pad in its slot A. The pads in the other three slots are "
                  "then in the list above, not connected at first."));
        }
    }

    auto& inputDevice = m_settings.get<SettingInputType>().value;

    if (ImGui::BeginCombo(_("Device type"), c_inputDevices[magic_enum::enum_integer<InputType>(inputDevice)]())) {
        for (auto i : magic_enum::enum_values<InputType>()) {
            if (ImGui::Selectable(c_inputDevices[magic_enum::enum_integer<InputType>(i)](), i == inputDevice)) {
                changed = true;
                inputDevice = i;
            }
        }

        ImGui::EndCombo();
    }
    changed |=
        ImGui::SliderFloat(_("Mouse sensitivity X"), &m_settings.get<SettingMouseSensitivityX>().value, 0.f, 10.f);
    changed |=
        ImGui::SliderFloat(_("Mouse sensitivity Y"), &m_settings.get<SettingMouseSensitivityY>().value, 0.f, 10.f);

    ImGui::TextUnformatted(_("Keyboard mapping"));
    if (ImGui::BeginTable("Mapping", 2, ImGuiTableFlags_SizingFixedSame | ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupColumn(_("Computer button mapping"));
        ImGui::TableSetupColumn(_("Gamepad button"));
        ImGui::TableHeadersRow();
        for (auto i = 0; i < 13; i++) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(c_buttonNames[i]());
            ImGui::TableSetColumnIndex(0);
            bool hasToPop = false;
            if (m_buttonToWait == i) {
                const ImVec4 highlight = ImGui::GetStyle().Colors[ImGuiCol_TextDisabled];
                ImGui::PushStyleColor(ImGuiCol_Button, highlight);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, highlight);
                hasToPop = true;
            }

            // The name of the mapped key
            const auto keyName = fmt::format("{}##{}", sdlScancodeToString(getButtonFromGUIIndex(i)), i);
            if (ImGui::Button(keyName.c_str(), ImVec2{-1, 0})) {
                m_buttonToWait = i;
            }
            if (hasToPop) {
                ImGui::PopStyleColor(2);
            }
        }
        for (auto i = 0; i < 4; i++) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(c_dpadDirections[i]());
            ImGui::TableSetColumnIndex(0);
            bool hasToPop = false;
            const auto absI = i + 13;
            if (m_buttonToWait == absI) {
                const ImVec4 highlight = ImGui::GetStyle().Colors[ImGuiCol_TextDisabled];
                ImGui::PushStyleColor(ImGuiCol_Button, highlight);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, highlight);
                hasToPop = true;
            }

            // The name of the mapped key
            const auto keyName = fmt::format("{}##{}", sdlScancodeToString(getButtonFromGUIIndex(absI)), absI);
            if (ImGui::Button(keyName.c_str(), ImVec2{-1, 0})) {
                m_buttonToWait = absI;
            }
            if (hasToPop) {
                ImGui::PopStyleColor(2);
            }
        }
        ImGui::EndTable();
    }

    const char* preview = _("No gamepad selected or connected");
    auto& id = m_settings.get<SettingControllerID>().value;
    SDL_Gamepad* selected =
        (id >= 0 && static_cast<unsigned>(id) < sizeof(s_pads->m_gamepads) / sizeof(s_pads->m_gamepads[0]))
            ? s_pads->m_gamepads[id]
            : nullptr;

    // Slot index -> displayable name. Empty slots are skipped during render but
    // we keep the slot index so the user's saved SettingControllerID continues
    // to refer to the same physical position.
    struct Entry {
        int slot;
        const char* name;
    };
    std::vector<Entry> gamepads;
    for (unsigned i = 0; i < sizeof(s_pads->m_gamepads) / sizeof(s_pads->m_gamepads[0]); i++) {
        SDL_Gamepad* g = s_pads->m_gamepads[i];
        if (!g) continue;
        const char* name = SDL_GetGamepadName(g);
        if (!name) name = "<unnamed gamepad>";
        gamepads.push_back({static_cast<int>(i), name});
        if (g == selected) preview = name;
    }

    if (ImGui::BeginCombo(_("Gamepad"), preview)) {
        for (const auto& entry : gamepads) {
            const auto gamepadName = fmt::format("{}##{}", entry.name, entry.slot);
            if (ImGui::Selectable(gamepadName.c_str())) {
                changed = true;
                id = entry.slot;
                map();
            }
        }

        ImGui::EndCombo();
    }

    if (m_changed) {
        changed = true;
        m_changed = false;
    }

    return changed;
}

int& PadsImpl::Pad::getButtonFromGUIIndex(int buttonIndex) {
    switch (buttonIndex) {
        case 0:
            return m_settings.get<Keyboard_PadCross>().value;
        case 1:
            return m_settings.get<Keyboard_PadSquare>().value;
        case 2:
            return m_settings.get<Keyboard_PadTriangle>().value;
        case 3:
            return m_settings.get<Keyboard_PadCircle>().value;
        case 4:
            return m_settings.get<Keyboard_PadSelect>().value;
        case 5:
            return m_settings.get<Keyboard_PadStart>().value;
        case 6:
            return m_settings.get<Keyboard_PadL1>().value;
        case 7:
            return m_settings.get<Keyboard_PadR1>().value;
        case 8:
            return m_settings.get<Keyboard_PadL2>().value;
        case 9:
            return m_settings.get<Keyboard_PadR2>().value;
        case 10:
            return m_settings.get<Keyboard_PadL3>().value;
        case 11:
            return m_settings.get<Keyboard_PadR3>().value;
        case 12:
            return m_settings.get<Keyboard_AnalogMode>().value;
        case 13:
            return m_settings.get<Keyboard_PadUp>().value;
        case 14:
            return m_settings.get<Keyboard_PadRight>().value;
        case 15:
            return m_settings.get<Keyboard_PadDown>().value;
        case 16:
            return m_settings.get<Keyboard_PadLeft>().value;
        default:
            abort();
            break;
    }
}

json PadsImpl::getCfg() {
    json ret = json::array();
    for (unsigned i = 0; i < c_allPads; i++) ret.push_back(padAt(i).getCfg());
    return ret;
}

json PadsImpl::Pad::getCfg() { return m_settings.serialize(); }

void PadsImpl::setCfg(const json& j) {
    if (j.count("pads") && j["pads"].is_array()) {
        auto padsCfg = j["pads"];
        for (unsigned i = 0; i < c_allPads; i++) {
            if (i < padsCfg.size()) {
                padAt(i).setCfg(padsCfg[i]);
            } else {
                padAt(i).setDefaults(i == 0);
            }
        }
    } else {
        setDefaults();
    }
}

void PadsImpl::Pad::setCfg(const json& j) {
    json cfg = j;
    PCSX::Pads::migrateKeyboardBindings(cfg);
    PCSX::Pads::migrateControllerBindings(cfg);
    m_settings.deserialize(cfg);
    map();
}

void PadsImpl::setDefaults() {
    for (unsigned i = 0; i < c_allPads; i++) padAt(i).setDefaults(i == 0);
}

void PadsImpl::Pad::setDefaults(bool firstController) {
    m_settings.reset();
    if (firstController) {
        m_settings.get<SettingConnected>() = true;
    }
    map();
}

void PadsImpl::setLua(PCSX::Lua L) {
    L.getfieldtable("PCSX", LUA_GLOBALSINDEX);

    // setting constants
    L.getfieldtable("CONSTS");
    L.getfieldtable("PAD");
    L.getfieldtable("BUTTON");

    L.push(lua_Number(0));
    L.setfield("SELECT");
    L.push(lua_Number(3));
    L.setfield("START");
    L.push(lua_Number(4));
    L.setfield("UP");
    L.push(lua_Number(5));
    L.setfield("RIGHT");
    L.push(lua_Number(6));
    L.setfield("DOWN");
    L.push(lua_Number(7));
    L.setfield("LEFT");
    L.push(lua_Number(8));
    L.setfield("L2");
    L.push(lua_Number(9));
    L.setfield("R2");
    L.push(lua_Number(10));
    L.setfield("L1");
    L.push(lua_Number(11));
    L.setfield("R1");
    L.push(lua_Number(12));
    L.setfield("TRIANGLE");
    L.push(lua_Number(13));
    L.setfield("CIRCLE");
    L.push(lua_Number(14));
    L.setfield("CROSS");
    L.push(lua_Number(15));
    L.setfield("SQUARE");

    L.pop();
    L.pop();
    L.pop();

    // pushing settings

    L.getfieldtable("settings");
    L.getfieldtable("pads");
    auto pushSettings = [this, L](unsigned pad) mutable {
        L.push(lua_Number(pad + 1));
        padAt(pad).m_settings.pushValue(L);
        L.settable();
    };
    for (unsigned i = 0; i < c_allPads; i++) pushSettings(i);
    L.pop();
    L.pop();

    L.getfieldtable("SIO0");
    L.getfieldtable("slots");

    // pads callbacks: slots[port].pads[1] is the pad on the port, and pads[2] to [4] are multitap slots B to D

    auto setCallbacks = [this, L](unsigned pad) mutable {
        L.getfieldtable(portOf(pad) + 1);
        L.getfieldtable("pads");
        L.getfieldtable(slotOf(pad) + 1);

        L.declareFunc(
            "getButton",
            [this, pad](PCSX::Lua L) -> int {
                int n = L.gettop();
                if (n == 0) {
                    return L.error("Not enough arguments to getButton");
                }
                if (!L.isnumber(1)) {
                    return L.error("Invalid argument to getButton");
                }
                unsigned button = L.checknumber(1);
                L.push((padAt(pad).guestButtons() & (1 << button)) == 0);
                return 1;
            },
            -1);
        L.declareFunc(
            "setOverride",
            [this, pad](PCSX::Lua L) -> int {
                int n = L.gettop();
                if (n == 0) {
                    return L.error("Not enough arguments to setOverride");
                }
                if (!L.isnumber(1)) {
                    return L.error("Invalid argument to setOverride");
                }
                auto& overrides = padAt(pad).m_data.overrides;
                unsigned button = L.checknumber(1);
                button = 1 << button;
                overrides &= ~button;
                return 0;
            },
            -1);
        L.declareFunc(
            "clearOverride",
            [this, pad](PCSX::Lua L) -> int {
                int n = L.gettop();
                if (n == 0) {
                    return L.error("Not enough arguments to clearOverride");
                }
                if (!L.isnumber(1)) {
                    return L.error("Invalid argument to clearOverride");
                }
                auto& overrides = padAt(pad).m_data.overrides;
                unsigned button = L.checknumber(1);
                button = 1 << button;
                overrides |= button;
                return 0;
            },
            -1);
        L.declareFunc(
            "setAnalogMode",
            [this, pad](PCSX::Lua L) -> int {
                int n = L.gettop();
                if (n == 0) {
                    padAt(pad).setAnalogFromButton(false);
                } else {
                    padAt(pad).setAnalogFromButton(L.toboolean());
                }
                return 0;
            },
            -1);
        L.declareFunc(
            "map",
            [this, pad](PCSX::Lua L) -> int {
                padAt(pad).map();
                return 0;
            },
            -1);

        L.pop();
        L.pop();
        L.pop();
    };

    for (unsigned i = 0; i < c_allPads; i++) setCallbacks(i);

    L.pop();
    L.pop();
    L.pop();

    assert(L.gettop() == 0);
}

PCSX::Pads* PCSX::Pads::factory() { return s_pads = new PadsImpl(); }
