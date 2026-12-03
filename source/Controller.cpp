#include "stdafx.h"
#include "Features.h"
#include "Game.h"
#define DIRECTINPUT_VERSION 0x0500
#include <dinput.h>

namespace
{
    using Game::Jump;
    constexpr uint16_t Menu = 0x08, Up = 0x10, Right = 0x20, Down = 0x40, Left = 0x80, CameraLeft = 0x100, CameraRight = 0x200, Cancel = 0x1000;
    constexpr int DpadUp = 0x422, DpadRight = 0x423, DpadDown = 0x424, DpadLeft = 0x425, LeftTrigger = 0x426, RightTrigger = 0x427; // pseudo-keys after the 32 joystick buttons

    struct Binding { int key; uint32_t actions; };

    Binding* bindings; // 38 entries, key -1 = empty
    uint64_t buttons; // buttons in bits 0-31, D-pad and triggers in bits 32-37
    bool valid; // buttons holds a fresh joystick sample
    uint16_t* actions; // actions pressed this frame
    int32_t* movement; // X, Y walking input; the game writes it only while the left stick is deflected
    uint32_t* directions; // Up/Down/Left/Right from the left stick
    uint16_t camera, triggers; // right stick and trigger states, kept between frames for hysteresis
    bool enhanced, rightStickCamera; // EnhancedControllerSupport and BindRightAnalogStickToCamera
    int (__cdecl* capture)();
    const char* (__cdecl* bindingName)(int key);
    int (__cdecl* configure)();
    uint8_t (__cdecl* keyPressed)(uint32_t key);

    struct
    {
        bool active;
        uint64_t held; // inputs still held from the press that opened the capture step
        uint16_t previous, pressed; // menu actions held last frame and pressed this frame
        DWORD repeatAt;
    } menu;

    void ReplaceDefault(uint32_t action, int keyboard, int button, int replacement, int reservedKey = -1, uint32_t sharedAction = 0)
    {
        // Rebinding an action in the controls menu removes its stock keyboard and joystick entries together.
        bool hasKeyboard = false;
        Binding* original = nullptr;
        for (int i = 0; i < 38; i++) {
            auto& binding = bindings[i];
            if (binding.key == -1) continue;
            if (binding.key == replacement && binding.actions != sharedAction)
                return; // keep a custom use of the destination button
            if (!(binding.actions & action)) continue;
            if (binding.actions != action) return;
            if (binding.key == keyboard) hasKeyboard = true;
            else if (binding.key == button && !original) original = &binding;
            else if (binding.key != reservedKey) return; // the action already has a custom binding
        }
        if (hasKeyboard && original)
            *original = {replacement, replacement == -1 ? 0u : action};
    }

    void __cdecl ApplyProfileDefaults()
    {
        ReplaceDefault(CameraLeft, DIK_DELETE, 0x406, -1);
        ReplaceDefault(CameraRight, DIK_NEXT, 0x407, -1);
        ReplaceDefault(Menu, DIK_RETURN, 0x408, 0x407, DIK_F2);
        ReplaceDefault(Cancel, DIK_X, 0x409, 0x401, DIK_ESCAPE, 0x8000); // share with Laser
    }

    uint16_t ExtraActions(unsigned pressed)
    {
        unsigned defaults = pressed & 15; // physical D-pad directions without an explicit direction binding
        uint16_t bound = 0;
        for (int i = 0; i < 38; i++) {
            const auto& binding = bindings[i];
            if (binding.key < DpadUp || binding.key > RightTrigger) continue;
            unsigned bit = 1u << (binding.key - DpadUp);
            if (!(pressed & bit)) continue;
            bound |= binding.actions;
            if (binding.actions & (Up | Right | Down | Left)) defaults &= ~bit;
        }
        return bound | (defaults << 4);
    }

    // Replaces the joystick GetDeviceState call: adds right stick camera control, D-pad and trigger bindings
    HRESULT WINAPI ReadJoystick(IDirectInputDevice2A* device, DWORD size, DIJOYSTATE* state)
    {
        HRESULT result = device->GetDeviceState(size, state);
        valid = SUCCEEDED(result);
        if (!valid)
            return result;
        // The game uses one joystick interface for the process lifetime.
        DIDEVICEOBJECTINSTANCEA object = {sizeof(object)};
        auto hasAxis = [&](DWORD offset) { return SUCCEEDED(device->GetObjectInfo(&object, offset, DIPH_BYOFFSET)); };
        // Xbox controllers report the right stick on Rx and both triggers on Z. Controllers with an Rz axis, such as PlayStation ones, report the right stick on Z.
        static const bool stickOnZ = hasAxis(DIJOFS_RZ);
        static const bool hasStick = hasAxis(stickOnZ ? DIJOFS_Z : DIJOFS_RX), hasTriggers = !stickOnZ && hasAxis(DIJOFS_Z);
        int rx = (stickOnZ ? state->lZ : state->lRx) - 0x8000, engage = 0x8000 * 35 / 100, release = 0x8000 * 25 / 100; // 0-65535 axis range, as the game assumes for X/Y
        if (!rightStickCamera || !hasStick) camera = 0;
        else if (rx <= -engage) camera = CameraLeft;
        else if (rx >= engage) camera = CameraRight;
        else if ((camera == CameraLeft && rx > -release) || (camera == CameraRight && rx < release)) camera = 0;
        if (!enhanced) {
            *actions |= camera;
            return result;
        }
        // Xbox-style combined Z; independent simultaneous triggers require XInput.
        int z = state->lZ - 0x8000;
        if (!hasTriggers) triggers = 0;
        else if (z >= engage) triggers = 16;
        else if (z <= -engage) triggers = 32;
        else if ((triggers == 16 && z < release) || (triggers == 32 && z > -release)) triggers = 0;
        DWORD pov = state->rgdwPOV[0];
        constexpr unsigned masks[] = {1, 3, 2, 6, 4, 12, 8, 9};
        unsigned dpad = pov < 36000 ? masks[((pov + 2250) / 4500) & 7] : 0;
        unsigned extra = dpad | triggers;
        buttons = (uint64_t)extra << 32;
        for (int i = 0; i < 32; i++)
            if (state->rgbButtons[i]) buttons |= 1ull << i;
        uint16_t bound = camera | ExtraActions(extra);
        *actions |= bound;
        if (bound & (Up | Right | Down | Left)) { // walk at full speed like the arrow keys; a deflected stick still overrides this
            movement[0] = ((bound & Right) ? 0x8000 : 0) - ((bound & Left) ? 0x8000 : 0);
            movement[1] = ((bound & Up) ? 0x8000 : 0) - ((bound & Down) ? 0x8000 : 0);
        }
        return result;
    }

    // Wraps the controls menu update: A changes, Start accepts, Cancel cancels, stick or D-pad up/down navigate
    int __cdecl Configure()
    {
        uint64_t sources = valid ? buttons : 0;
        DWORD now = GetTickCount();
        uint16_t navigation = valid ? (*directions | ExtraActions((sources >> 32) & 15)) & (Up | Down) : 0;
        uint16_t down = navigation | (*actions & Cancel) |
            ((sources & 1) ? Jump : 0) | ((sources & 0x80) ? Menu : 0);
        menu.pressed = menu.active ? down & ~menu.previous : 0;
        if (!menu.active || navigation != (menu.previous & (Up | Down))) {
            menu.repeatAt = now + 350;
        } else if (navigation && (int)(now - menu.repeatAt) >= 0) {
            menu.pressed |= navigation;
            menu.repeatAt = now + 120;
        }
        menu.active = true;
        menu.previous = down;
        return configure();
    }

    // Wraps the controls menu's key checks (Up, Down, Esc, Return, Space): adds the synthesized controller presses
    uint8_t __cdecl KeyPressed(uint32_t key)
    {
        uint8_t pressed = keyPressed(key);
        if (!menu.active)
            return 0;
        uint16_t action = key == 0xC8 ? Up : key == 0xD0 ? Down : key == 0x01 ? Cancel : key == 0x1C ? Menu : key == 0x39 ? Jump : 0;
        if (menu.pressed & action)
            pressed = 0x80;
        if (pressed && key == 0x39)
            menu.held = valid ? buttons : 0;
        if (pressed && (key == 0x01 || key == 0x1C))
            menu.active = false; // Esc or Return ends the menu; ignore the later checks this frame
        return pressed;
    }

    // Replaces the controls menu's key capture: waits for held inputs to release, and allows D-pad and trigger bindings
    int __cdecl Capture()
    {
        int key = capture();
        if (valid)
            menu.held &= buttons;
        if (menu.held)
            return key == 0x01 ? key : -1;
        if (valid && (key == -1 || key == 0x800)) // nothing, or an analog stick direction
            for (int i = 0; i < 6; i++)
                if (buttons & (1ull << (32 + i))) return DpadUp + i;
        return key;
    }

    const char* __cdecl BindingName(int key, uint32_t action)
    {
        static const char* names[] = {"dpad up", "dpad right", "dpad down", "dpad left", "l trigger", "r trigger"};
        if (key == -1)
            for (int i = 0; i < 4; i++)
                if (action == (unsigned)(Up << i) && (ExtraActions(1u << i) & action)) return names[i];
        return key >= DpadUp && key <= RightTrigger ? names[key - DpadUp] : bindingName(key);
    }

    uint16_t* pauseActions;
    uint16_t* previousPauseActions;
    uint16_t* pausePage;
    void (__cdecl* pauseMenu)();

    void __cdecl SpecialPauseMenu()
    {
        uint16_t current = *pauseActions, previous = *previousPauseActions;
        uint16_t pressed = current & ~previous;
        bool discard = *pausePage == 2 || *pausePage == 3; // Volume or exit confirmation
        bool openShortMenu = (pressed & Cancel) || (discard && (pressed & 1)); // bit 1 opens the short menu natively
        if ((pressed & Menu) || ((current & Cancel) && (pressed & Jump)))
            Game::updateGameInput(); // held buttons must not fire again when gameplay resumes
        if (!openShortMenu && !(discard && (pressed & Menu))) {
            pauseMenu();
            return;
        }
        // Native Cancel discards the volume preview or pending quit and resets the selection.
        *pauseActions = discard ? Cancel : 1;
        if (!openShortMenu) *pauseActions |= Menu; // Menu also resumes play
        *previousPauseActions = 0;
        pauseMenu();
        if (discard && openShortMenu) *pausePage = 4;
        *pauseActions = current;
        *previousPauseActions = previous;
    }

    uint16_t* pauseSelection; // highlighted item of the pause menu

    // Cancel on the pause menu's main page selects continue, without firing the actions that share its button when play resumes
    struct PauseCancel
    {
        void operator()(injector::reg_pack& regs)
        {
            if (regs.ecx) { // cancel was pressed
                regs.edx &= ~0xFFFFu; // dx: the item to act on
                *pauseSelection = 0;
                Game::updateGameInput();
            }
        }
    };
}

void Controller::Install(CIniReader& iniReader, bool specialPauseMenu)
{
    hook::pattern pattern;
    /* Make first-person Up look up and Down look down */
    if (iniReader.ReadBoolean(INI_KEY, "UninvertCamera", true)) {
        pattern = hook::pattern("C7 05 ? ? ? ? 00 00 00 00 8B 6C 24 48 8B C3 0F AF C6"); //403FB3
        injector::WriteMemory<uint16_t>(pattern.get_first(0), 0x2583, true); // mov dword [x], 0 -> and dword [x], 0 (3 bytes shorter)
        injector::WriteMemory<uint32_t>(pattern.get_first(6), 0x90DFF700, true); // imm8 0; neg edi (manual pitch delta); nop
    }

    /* Better controller support */
    enhanced = iniReader.ReadBoolean(INI_KEY, "EnhancedControllerSupport", true);
    rightStickCamera = iniReader.ReadBoolean(INI_KEY, "BindRightAnalogStickToCamera", true);
    if (enhanced || rightStickCamera) {
        pattern = hook::pattern("66 8B 3D ? ? ? ? BB C0 2B 00 00"); //414C6E
        actions = *pattern.get_first<uint16_t*>(3);
        pattern = hook::pattern("68 ? ? ? ? 6A 50 50 8B 08 FF 51 24"); //414C47
        injector::MakeCALL(pattern.get_first(8), ReadJoystick); // replaces mov ecx,[eax]; call [ecx+24h] (GetDeviceState)
    }
    if (enhanced) {
        pattern = hook::pattern("B9 ? ? ? ? 8B 31 81 FE 00 04 00 00 7C 15"); //414C91
        bindings = *pattern.get_first<Binding*>(1);
        pattern = hook::pattern("A3 ? ? ? ? 89 0D ? ? ? ? 66 89 3D ? ? ? ? 5F 5E 5D 5B C3"); //414DF4
        movement = *pattern.get_first<int32_t*>(1);

        // Apply controller defaults after the optional Toy299.sav load (the original call is a no-op)
        pattern = hook::pattern("E8 ? ? ? ? E8 ? ? ? ? E8 ? ? ? ? 5E 5D 5B 81 C4 04 02 00 00 C3"); //48E96F
        injector::MakeCALL(pattern.get_first(5), ApplyProfileDefaults);

        pattern = hook::pattern("E8 ? ? ? ? 8B F0 83 FE FF 0F 84"); //49C923
        capture = injector::MakeCALL(pattern.get_first(0), Capture).get();
        pattern = hook::pattern("50 E8 ? ? ? ? 8B ? 24 18 8B F8 A1"); //49C4EF
        bindingName = injector::MakeCALL(pattern.get_first(1), BindingName).get();

        // Rebinding replaces only the selected action's key, so several actions can share a key or button
        pattern = hook::pattern("? E8 ? ? ? ? 56 E8 ? ? ? ? 8B ? ? ? ? ? C7 05"); //49C9B5
        injector::MakeNOP(pattern.get_first(7), 5); // call that removed the key from every binding

        // Operate the controls menu with the controller
        pattern = hook::pattern("89 15 ? ? ? ? 7D 0D BA 80 00 00 00"); //414DA7
        directions = *pattern.get_first<uint32_t*>(2);
        pattern = hook::pattern("3B E8 75 09 E8 ? ? ? ? 89 44 24 ?"); //43777E
        configure = injector::MakeCALL(pattern.get_first(4), Configure).get();
        uintptr_t configureAddress = (uintptr_t)configure; //49C420
        hook::range_pattern(configureAddress, configureAddress + 0x600, "E8 ? ? ? ? 83 C4 04 84 C0").for_each_result([](const hook::pattern_match& match) {
            keyPressed = injector::MakeCALL(match.get<void>(), KeyPressed).get(); // the menu's five key checks
        });
        pattern = hook::pattern("75 ? 68 ? ? ? ? 68 ? 00 00 00 68 A0 00 00 00 E8 ? ? ? ? 68 00 06 00 00 6A 01 53 68 ? ? ? ? 68 ? 00 00 00"); //49C6D6
        injector::WriteMemory(pattern.get_first(3), "ABto select, jump to change", true); // AB are the game's arrow glyphs
        injector::WriteMemory(pattern.get_first(31), "menu to accept, esc to cancel", true);
    }

    if (specialPauseMenu) {
        pattern = hook::pattern("83 C4 08 E8 ? ? ? ? 5F 5E 5D 5B 83 C4 20 C3"); //49E5FC
        auto menu = injector::MakeCALL(pattern.get_first(3), SpecialPauseMenu); //49F4B0
        pauseMenu = menu.get();
        pauseActions = injector::ReadMemory<uint16_t*>(menu + 3); // mov ax,[current]
        previousPauseActions = injector::ReadMemory<uint16_t*>(menu + 28); // test [previous],bl
        pausePage = injector::ReadMemory<uint16_t*>(menu + 0x39); // mov word ptr [page],4
    } else if (enhanced) {
        // Cancel on the pause menu's main page selects continue
        pattern = hook::pattern("3B CE 74 09 66 89 35 ? ? ? ? EB 05 66 3B D6 75 46"); //49F96C
        pauseSelection = *pattern.get_first<uint16_t*>(7);
        pattern = hook::pattern("3B CE 0F 85 ? ? ? ? 66 3B D6 75 46"); //49F5EC
        injector::MakeInline<PauseCancel>(pattern.get_first(0), pattern.get_first(8)); // cmp ecx,esi; jne (do nothing)
    }
}
