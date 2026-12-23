#include "Features.h"
#include "Game.h"
#define DIRECTINPUT_VERSION 0x0500
#include <dinput.h>
#include <SDL3/SDL.h>
#include "ButtonIcons.h"

namespace
{
    using Game::Jump;
    constexpr uint16_t Menu = 0x08, Up = 0x10, Right = 0x20, Down = 0x40, Left = 0x80, CameraLeft = 0x100, CameraRight = 0x200, Cancel = 0x1000;
    // Controller input n is bit n of Input::pressed and binding key 0x400 + n
    constexpr int South = 0, Start = 7, DpadUp = 34, RightStickUp = 40, Inputs = 44;
    constexpr int Threshold = 11200; // the game's left stick threshold
    // Escape unbinds a row that waits: Capture returns a controller key that no input has, or no key
    constexpr int NoInput = 0x420, NoKey = 0;

    struct Binding { int key; uint32_t actions; };
    // All open gamepads combined; raw, family, faces and has describe the one a button was pressed on last
    struct Input { bool open, raw; uint8_t family; int8_t faces[4]; int16_t x, y; uint64_t pressed, has; };

    Binding* bindings; // 38 entries, key -1 = empty
    uint16_t* actions; // actions pressed this frame
    int32_t* movement; // X, Y walking input; the game writes it only while the left stick is deflected
    DIJOYSTATE* state;
    HANDLE request, sampled; // events: the game asks for a sample, the SDL thread has stored one
    Input sample, pad; // the SDL thread's sample and the game's copy of it
    uint8_t vibration, rumble; // the frame's vibration and the SDL thread's copy of it: bit 0 the small motor, bits 1-7 the large motor's strength
    int32_t* vibrationTicks;
    uint8_t* options; // the save's options: bit 0x80 is the vibration
    uint8_t* startOptions; // the value that the game gives them at its start
    const uint32_t* itemY; // rows of the options menu's fourth and fifth item
    int testTicks; // of the vibration screen's test
    void (__cdecl* drawText)(int y, const char* text, int style);
    void (__cdecl* drawTile)(int x, int y, int sheet, int tile);
    int (__cdecl* capture)();
    void (__cdecl* add)(int key, uint32_t actions);
    const char* (__cdecl* bindingName)(int key);
    void (__cdecl* drawName)(int x, int y, const char* name, int style, int align, int scale);
    void (__cdecl* queueSprite)(float x, float y, float width, float height, const float* uv, const float* uv2, int texture, uint32_t color, int flags);
    uint32_t (__cdecl* applyGamma)(uint32_t color);
    char label[3]; // BindingName's result for an icon: its index in buttonIcons, then the text behind it
    int (__cdecl* configure)();
    uint8_t (__cdecl* keyPressed)(uint32_t key);

    struct
    {
        bool active;
        bool keyboard; // a key operated the menu last
        uint64_t held; // inputs still held from the press that opened the capture step
        uint16_t previous, pressed; // menu actions held last frame and pressed this frame
        DWORD repeatAt;
    } menu;

    // Inputs 0-9 have the button order of an Xbox controller in DirectInput, so saved bindings keep their meaning
    constexpr struct { int input; SDL_GamepadButton button; } buttons[] = {
        {0, SDL_GAMEPAD_BUTTON_SOUTH}, {1, SDL_GAMEPAD_BUTTON_EAST}, {2, SDL_GAMEPAD_BUTTON_WEST}, {3, SDL_GAMEPAD_BUTTON_NORTH},
        {4, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}, {5, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER}, {6, SDL_GAMEPAD_BUTTON_BACK}, {7, SDL_GAMEPAD_BUTTON_START},
        {8, SDL_GAMEPAD_BUTTON_LEFT_STICK}, {9, SDL_GAMEPAD_BUTTON_RIGHT_STICK}, {10, SDL_GAMEPAD_BUTTON_GUIDE}, {11, SDL_GAMEPAD_BUTTON_MISC1},
        {12, SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1}, {13, SDL_GAMEPAD_BUTTON_LEFT_PADDLE1}, {14, SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2}, {15, SDL_GAMEPAD_BUTTON_LEFT_PADDLE2},
        {16, SDL_GAMEPAD_BUTTON_TOUCHPAD}, {17, SDL_GAMEPAD_BUTTON_MISC2}, {18, SDL_GAMEPAD_BUTTON_MISC3}, {19, SDL_GAMEPAD_BUTTON_MISC4},
        {20, SDL_GAMEPAD_BUTTON_MISC5}, {21, SDL_GAMEPAD_BUTTON_MISC6},
        {34, SDL_GAMEPAD_BUTTON_DPAD_UP}, {35, SDL_GAMEPAD_BUTTON_DPAD_RIGHT}, {36, SDL_GAMEPAD_BUTTON_DPAD_DOWN}, {37, SDL_GAMEPAD_BUTTON_DPAD_LEFT},
    };
    // The triggers, then right stick up, right, down, left
    constexpr struct { int input; SDL_GamepadAxis axis; int sign; } axes[] = {
        {38, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 1}, {39, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 1}, {40, SDL_GAMEPAD_AXIS_RIGHTY, -1},
        {41, SDL_GAMEPAD_AXIS_RIGHTX, 1}, {42, SDL_GAMEPAD_AXIS_RIGHTY, 1}, {43, SDL_GAMEPAD_AXIS_RIGHTX, -1},
    };
    // No axis but the left stick's: another one can be a trigger, which rests at one end
    constexpr char rawMapping[] = "*,raw,a:b0,b:b1,x:b2,y:b3,leftshoulder:b4,rightshoulder:b5,back:b6,start:b7,leftstick:b8,rightstick:b9,guide:b10,misc1:b11,"
        "paddle1:b12,paddle2:b13,paddle3:b14,paddle4:b15,touchpad:b16,misc2:b17,misc3:b18,misc4:b19,misc5:b20,misc6:b21,"
        "leftx:a0,lefty:a1,dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8,";

    // SDL has its own thread: it reads window messages and initializes COM on the thread that runs it
    DWORD WINAPI SdlThread(LPVOID)
    {
        SDL_SetHintWithPriority(SDL_HINT_TIMER_RESOLUTION, "0", SDL_HINT_OVERRIDE);
        SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "auto", SDL_HINT_OVERRIDE);
        SDL_SetHintWithPriority(SDL_HINT_NO_SIGNAL_HANDLERS, "1", SDL_HINT_OVERRIDE); // SDL otherwise takes over Ctrl+C in a process with a console
        if (!SDL_Init(SDL_INIT_GAMEPAD)) return 0;
        SDL_JoystickID used = 0, touched = 0; // the gamepad a button was pressed on last: used for the icons, touched for the vibration
        for (;;) {
            // While the game asks for no sample, SDL still has to end a vibration whose time is up
            while (WaitForSingleObject(request, 100) == WAIT_TIMEOUT) SDL_UpdateGamepads();
            SDL_Event event;
            while (SDL_PollEvent(&event)) { // also updates the gamepads' state
                if (event.type == SDL_EVENT_JOYSTICK_ADDED) {
                    // A wheel, flight stick or throttle gets no mapping: its resting axes would hold a direction
                    SDL_JoystickType type = SDL_GetJoystickTypeForID(event.jdevice.which);
                    if (!SDL_IsGamepad(event.jdevice.which) && type != SDL_JOYSTICK_TYPE_WHEEL && type != SDL_JOYSTICK_TYPE_FLIGHT_STICK && type != SDL_JOYSTICK_TYPE_THROTTLE)
                        SDL_SetGamepadMapping(event.jdevice.which, rawMapping);
                } else if (event.type == SDL_EVENT_GAMEPAD_ADDED)
                    SDL_OpenGamepad(event.gdevice.which);
                else if (event.type == SDL_EVENT_GAMEPAD_REMOVED)
                    SDL_CloseGamepad(SDL_GetGamepadFromID(event.gdevice.which));
                else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
                    used = touched = event.gbutton.which;
            }
            Input next = {};
            SDL_JoystickID* ids = SDL_GetGamepads(nullptr);
            for (int i = 0; ids && ids[i]; i++) {
                SDL_Gamepad* gamepad = SDL_GetGamepadFromID(ids[i]);
                if (!gamepad) continue; // it failed to open
                next.open = true;
                if (!SDL_GetGamepadFromID(used)) used = ids[i]; // no button pressed yet, or that gamepad is gone
                if (ids[i] == used) {
                    // SDL gives rawMapping to later joysticks of the same model by itself, so the mapping's name marks it
                    const char* name = SDL_GetGamepadName(gamepad);
                    next.raw = name && !strcmp(name, "raw");
                    const unsigned type = SDL_GetGamepadType(gamepad);
                    if (type < sizeof(families)) next.family = families[type];
                    // The Steam Controller of 2015, with Valve's product IDs below the Steam Deck's, has none of that family's marks
                    if (type == SDL_GAMEPAD_TYPE_STEAM && SDL_GetGamepadVendor(gamepad) == 0x28DE && SDL_GetGamepadProduct(gamepad) < 0x1205) next.family = 0;
                    for (const auto& item : buttons)
                        if (SDL_GamepadHasButton(gamepad, item.button)) next.has |= 1ull << item.input;
                    for (const auto& item : axes)
                        if (SDL_GamepadHasAxis(gamepad, item.axis)) next.has |= 1ull << item.input;
                    for (int b = 0; b < 4; b++) {
                        const unsigned face = SDL_GetGamepadButtonLabel(gamepad, buttons[b].button);
                        next.faces[b] = face < sizeof(faceIcons[0]) ? faceIcons[type == SDL_GAMEPAD_TYPE_XBOX360 || type == SDL_GAMEPAD_TYPE_XBOXONE][face] : -1;
                    }
                }
                if (ids[i] == touched) {
                    // Wine ends a vibration after a second unless a strength changes, so both alternate between two near values
                    const int refresh = GetTickCount() / 500 % 2;
                    // Vibration strength tuned by hand so it's not excessive (tested on xbox, steam, switch): large motor up to 18% [47/258], small motor 75% when on.
                    SDL_RumbleGamepad(gamepad, (rumble & 0xFE) * (47 + refresh), (rumble & 1) * (0xFFFF * 75 / 100 + refresh), 100); // each sample renews the 100 ms
                }
                for (const auto& item : buttons)
                    if (SDL_GetGamepadButton(gamepad, item.button)) next.pressed |= 1ull << item.input;
                for (const auto& item : axes)
                    if (SDL_GetGamepadAxis(gamepad, item.axis) * item.sign > Threshold) next.pressed |= 1ull << item.input;
                int x = SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTX), y = SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTY);
                if (abs(x) > abs(next.x)) next.x = x;
                if (abs(y) > abs(next.y)) next.y = y;
            }
            SDL_free(ids);
            sample = next;
            SetEvent(sampled);
        }
    }

    Binding* Find(uint32_t action, bool controller)
    {
        for (int i = 0; i < 38; i++)
            if (bindings[i].actions == action && (bindings[i].key >= 0x400) == controller) return &bindings[i];
        return nullptr;
    }

    constexpr uint32_t NoDirection = ~(uint32_t)(Up | Right | Down | Left);
    // Camera Right comes before Menu: its stock button, Start, is Menu's default
    constexpr struct Default { uint32_t action; int key, stockKey, stockButton; uint32_t shared; } defaults[] = {
        {CameraLeft, 0x42B, DIK_DELETE, 0x406, 0}, // right stick left
        {CameraRight, 0x429, DIK_NEXT, 0x407, 0}, // right stick right
        {Menu, 0x407, DIK_RETURN, 0x408, 0}, // Start
        {Cancel, 0x401, DIK_X, 0x409, 0x8000}, // B, shared with Laser
        {Up, 0x422, -1, -1, NoDirection}, {Right, 0x423, -1, -1, NoDirection}, {Down, 0x424, -1, -1, NoDirection}, {Left, 0x425, -1, -1, NoDirection}, // the D-pad
    };

    void SetDefault(const Default& item, bool replaceStock)
    {
        for (int i = 0; i < 38; i++)
            if (bindings[i].key == item.key && (bindings[i].actions & ~item.shared)) return; // an action that may not share the input has it
        Binding* controller = Find(item.action, true), * keyboard = Find(item.action, false);
        if (!controller) add(item.key, item.action);
        else if (replaceStock && controller->key == item.stockButton && keyboard && keyboard->key == item.stockKey) controller->key = item.key;
    }

    void __cdecl ApplyProfileDefaults()
    {
        // Controller::Install can run inside DllMain, where it must not load a DLL or use the game's error exit
        if (!LoadLibraryA("SDL3.dll"))
            Game::getErrorHandler("ToyStory2Fix/source/Controller.cpp", __LINE__)("SDL3.dll from ToyStory2Fix is missing.\r\n\r\nCopy it from the ToyStory2Fix ZIP file into the game folder, next to toy2.exe.");
        CreateThread(nullptr, 0, SdlThread, nullptr, 0, nullptr);
        // The game's store of 0xC0 at its start would overwrite any vibration bit read from Toy200.sav
        if (startOptions) injector::WriteMemory<uint8_t>(startOptions, 0x40 | (*options & 0x80), true);
        // A table without the mark, NoInput for no action, is not from this fix: its stock buttons are the game's
        const bool replaceStock = !Find(0, true);
        if (replaceStock) add(NoInput, 0);
        for (const auto& item : defaults)
            SetDefault(item, replaceStock);
    }

    uint16_t Bound(uint64_t pressed)
    {
        uint16_t bound = 0;
        for (int i = 0; i < 38; i++) {
            unsigned input = (unsigned)bindings[i].key - 0x400; // a loaded key can be any value
            if (input < Inputs && (pressed >> input & 1)) bound |= bindings[i].actions;
        }
        return bound;
    }

    // Runs in each frame of play while the save's vibration bit is set: ecx is the frame's vibration before the large motor's rest
    void __fastcall Vibration(uint32_t value)
    {
        *vibrationTicks = value ? *vibrationTicks + *Game::speedMultiplier : 0;
        if (*vibrationTicks > 360) *vibrationTicks = 300;
        vibration = *vibrationTicks > 329 ? value & 1 : value; // as on the PlayStation, the large motor rests for half of each second after 5.5 seconds
    }

    // Wraps the options menu's draw of its fourth item's name: adds the vibration item in the fifth row
    void __cdecl DrawItemNames(int y, const char* name, int style)
    {
        testTicks = 0; // the item is closed: its test starts anew when it opens
        drawText(itemY[1] + 14, "vibration", style);
        drawText(y, name, style); // last, so the compiler emits a jump: the game's draw runs at its original stack depth
    }

    // The PlayStation game's vibration screen, with the pictures that the game keeps. The options menu calls it for an open item, with its cursor's row times 256
    uint32_t __stdcall VibrationScreen(uint32_t cursor)
    {
        if (cursor == itemY[1] << 8) { // the fifth item is the open one
            if (*actions & Right) *options |= 0x80; // the menu's Cancel puts the options back
            if (*actions & Left) *options &= ~0x80;
            const bool on = *options & 0x80;
            const int picture = GetTickCount() / 33; // 30 a second
            drawText(50, "vibration", 0);
            if (on) drawTile(122, 79, 61, picture % 6); // Buzz shakes
            else drawTile(126, 79, picture % 12 < 6 ? 59 : 60, picture % 6); // Buzz stands
            if (picture % 20 < 10) drawTile(on ? 50 : 239, 158, 56, on ? 3 : 2); // the arrow to the other state blinks
            // The PlayStation's test: 10 seconds of the large motor at 100, with the small motor in every other tenth of a second
            testTicks = on ? testTicks + *Game::speedMultiplier : 0;
            if (on && testTicks <= 600) vibration = picture % 6 < 3 ? 101 : 100;
        }
        return itemY[0] << 8; // what the replaced instructions left in eax
    }

    // Replaces the game's joystick read. False makes the game skip its joystick code
    bool __cdecl ReadGamepads()
    {
        static bool busy; // SDL has not finished the last sample: it can take long while it scans for devices
        if (!busy) rumble = vibration; // SDL reads rumble only between request and sampled
        vibration = 0; // a frame that stores none has none, as in the pause menu
        if (!busy) SetEvent(request);
        busy = WaitForSingleObject(sampled, busy ? 0 : 5) == WAIT_TIMEOUT;
        if (!busy) pad = sample; // SDL writes sample only between request and sampled
        state->lX = pad.x + 0x8000; // the game maps the left stick itself
        state->lY = pad.y + 0x8000;
        memcpy(state->rglSlider, &pad.pressed, sizeof(pad.pressed)); // the pressed inputs for other tools such as Toy2UtilityBelt, in a field the game does not read
        uint16_t bound = Bound(pad.pressed);
        *actions |= bound;
        if (bound & (Up | Right | Down | Left)) { // walk at full speed like the arrow keys; a deflected stick still overrides this
            movement[0] = ((bound & Right) ? 0x8000 : 0) - ((bound & Left) ? 0x8000 : 0);
            movement[1] = ((bound & Up) ? 0x8000 : 0) - ((bound & Down) ? 0x8000 : 0);
        }
        return pad.open;
    }

    // Wraps the controls menu update: A changes, Start accepts, Cancel cancels, stick or D-pad up/down navigate
    int __cdecl Configure()
    {
        DWORD now = GetTickCount();
        uint16_t bound = Bound(pad.pressed & ~(1ull << South | 1ull << Start)); // A and Start are the list's own buttons
        uint16_t navigation = (bound & (Up | Down)) | (pad.y < -Threshold ? Up : pad.y > Threshold ? Down : 0);
        uint16_t down = navigation | (bound & Cancel) | ((pad.pressed >> South & 1) ? Jump : 0) | ((pad.pressed >> Start & 1) ? Menu : 0);
        menu.pressed = down & ~menu.previous;
        if (navigation != (menu.previous & (Up | Down))) {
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
        uint16_t action = key == DIK_UP ? Up : key == DIK_DOWN ? Down : key == DIK_ESCAPE ? Cancel : key == DIK_RETURN ? Menu : key == DIK_SPACE ? Jump : 0;
        if (menu.pressed & action)
            pressed = 0x80;
        if (pressed)
            menu.keyboard = !(menu.pressed & action);
        if (pressed && key == DIK_SPACE)
            menu.held = pad.pressed;
        if (pressed && (key == DIK_ESCAPE || key == DIK_RETURN))
            menu.active = false; // Esc or Return ends the menu; ignore the later checks this frame
        return pressed;
    }

    // Wraps the controls menu's key capture: adds the controller inputs, and Escape unbinds
    int __cdecl Capture()
    {
        int key = capture(); // a key, 0x800 while the left stick is deflected, or -1
        menu.held &= pad.pressed;
        if (key == DIK_ESCAPE) {
            keyPressed(key); // consumes the press, so a held Escape does not leave the menu
            return pad.open && !menu.keyboard ? NoInput : NoKey;
        }
        if (key == -1 || key == 0x800)
            for (int i = 0; i < Inputs; i++)
                if ((pad.pressed & ~menu.held) >> i & 1) return 0x400 + i;
        return key;
    }

    // Replaces the controls menu's store of a captured key: it becomes the action's binding of its kind
    void __cdecl Store(int key, uint32_t action)
    {
        Binding* binding = Find(action, key >= 0x400);
        if (key == NoKey) {
            if (binding) *binding = {-1, 0};
            return;
        }
        menu.keyboard = key < 0x400;
        if (binding) binding->key = key;
        else add(key, action);
    }

    const char* __cdecl BindingName(int key, uint32_t action)
    {
        // Names of inputs without an icon. The first seven are the columns of familyIcons
        static const struct { unsigned input; const char* name; } roles[] = {
            {4, "l shoulder"}, {5, "r shoulder"}, {6, "select"}, {7, "start"}, {10, "guide"}, {38, "l trigger"}, {39, "r trigger"},
            {12, "r paddle 1"}, {13, "l paddle 1"}, {14, "r paddle 2"}, {15, "l paddle 2"}, {16, "touchpad"},
        };
        const bool controller = pad.open && !menu.keyboard;
        const Binding* binding = Find(action, controller);
        // No binding: the fixed key. The game picks it itself for -1, but has F1 and F2 crossed
        key = binding ? binding->key : action == Jump ? DIK_F1 : action == Menu ? DIK_F2 : -1;
        if (!controller) return bindingName(key);
        const unsigned input = key - 0x400; // beyond Inputs without a controller binding
        if (input >= Inputs || !(pad.has >> input & 1)) return "???"; // the game's text for no binding
        if (pad.raw && input < DpadUp) return bindingName(key); // a button of a joystick with rawMapping: the game's joy N
        unsigned role = 0;
        while (role < std::size(roles) && roles[role].input != input) role++;
        const int icon = input < 4 ? pad.faces[input] : role < 7 ? familyIcons[pad.family][role] : sharedIcons[input];
        if (icon < 0) return role < std::size(roles) ? roles[role].name : bindingName(key);
        label[0] = icon;
        label[1] = input < RightStickUp ? 0 : "ADBC"[input - RightStickUp]; // a right stick direction: its arrow in the game's font
        return label;
    }

    // Wraps the menu's draw of a binding name at x, y of its 320 x 256 canvas: draws label as an icon
    void __cdecl DrawBindingName(int x, int y, const char* name, int style, int align, int scale)
    {
        if (name != label) return drawName(x, y, name, style, align, scale);
        static const float uv[2] = {};
        // An icon pixel: 2 screen pixels at 540 lines, square on the 4:3 picture
        const float height = 1.0f / 270, width = height * 0.75f, overlap = 1.0f / 65536;
        const uint32_t gamma = applyGamma(64) & 0xFF; // 64 times the factor by which the game multiplies a sprite's color: 2, 2.5 or 3
        // Right of the menu's scroll arrow, or centered below the action and clear of the lower arrow
        if (align) { x -= label[1] ? 12 : 7; y--; } else x += 3;
        const uint64_t* icon = buttonIcons[label[0]];
        for (int row = 0; row < 16; row++)
            for (int column = 0, start = 0; column < 16; column++) {
                const uint32_t pixel = icon[row] >> (60 - 4 * column) & 15;
                if (column < 15 && pixel == (icon[row] >> (56 - 4 * column) & 15)) continue; // the run of equal pixels from start goes on
                if (pixel) {
                    uint32_t color = 0xFF000000;
                    for (int shift = 0; shift < 24; shift += 8) color |= ((iconColors[pixel] >> shift & 0xFF) * 64 + gamma - 1) / gamma << shift;
                    // Edges slightly early: one on a screen pixel's center then rounds alike for both neighbors
                    queueSprite(x / 320.0f + start * width - 2 * overlap, (y - 2) / 256.0f + row * height - 2 * overlap,
                                (column + 1 - start) * width + overlap, height + overlap, uv, uv, 0, color, 0xC40);
                }
                start = column + 1;
            }
        if (label[1]) drawName(x + 14, y, label + 1, style, 0, scale);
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

void Controller::Install(CIniReader& iniReader)
{
    hook::pattern pattern;
    /* Make first-person Up look up and Down look down */
    if (iniReader.ReadBoolean(INI_KEY, "UninvertCamera", false)) {
        pattern = hook::pattern("C7 05 ? ? ? ? 00 00 00 00 8B 6C 24 48 8B C3 0F AF C6"); //403FB3
        injector::WriteMemory<uint16_t>(pattern.get_first(0), 0x2583, true); // mov dword [x], 0 -> and dword [x], 0 (3 bytes shorter)
        injector::WriteMemory<uint32_t>(pattern.get_first(6), 0x90DFF700, true); // imm8 0; neg edi (manual pitch delta); nop
    }

    /* Better controller support */
    const bool enhanced = iniReader.ReadBoolean(INI_KEY, "EnhancedControllerSupport", true);
    if (enhanced) {
        request = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        sampled = CreateEventA(nullptr, FALSE, FALSE, nullptr);

        // Replace the game's joystick read: its check for a joystick, Poll, Acquire and GetDeviceState
        pattern = hook::pattern("39 3D ? ? ? ? 0F 84 ? ? ? ? A1 ? ? ? ? 50 8B 08 FF 51 64 85 C0 74 0B A1 ? ? ? ? 50 8B 10 FF 52 1C A1 ? ? ? ? 68 ? ? ? ? 6A 50 50 8B 08 FF 51 24 85 C0 74 0B A1 ? ? ? ? 50 8B 10 FF 52 1C A1 ? ? ? ? 8B 15 ? ? ? ? 66 8B 3D ? ? ? ? BB C0 2B 00 00"); //414C1C
        state = *pattern.get_first<DIJOYSTATE*>(0x2C);
        actions = *pattern.get_first<uint16_t*>(0x55);
        auto noJoystick = injector::ReadRelativeOffset(pattern.get_first(8)); // where the check jumps without a joystick
        injector::MakeCALL(pattern.get_first(0), ReadGamepads);
        injector::WriteMemory<uint32_t>(pattern.get_first(5), 0x3E75C084, true); // test al,al; jnz to the code after GetDeviceState
        injector::MakeJMP(pattern.get_first(9), noJoystick);
        // The game opens no joystick itself: SDL asks for exclusive access to DirectInput devices
        pattern = hook::pattern("A1 ? ? ? ? 57 33 FF 3B C5 0F 8E ? ? ? ? 53 56 BB ? ? ? ? A1"); //4153BA
        injector::WriteMemory<uint16_t>(pattern.get_first(10), 0xE990, true); // jle -> jmp: skip the device loop, as without a joystick
        // The game reads the keyboard in a session only if its Acquire at startup succeeds. It acquires the keyboard again in each frame, so allow it to read without the initial Acquire result.
        pattern = hook::pattern("6A 06 ? 8B 08 50 FF 51 34 85 C0 75 19 A1 ? ? ? ? 50 8B 08 FF 51 1C 85 C0 75 0A C7 05 ? ? ? ? 01 00 00 00"); //415373
        injector::MakeNOP(pattern.get_first(26), 2);

        pattern = hook::pattern("B9 ? ? ? ? 8B 31 81 FE 00 04 00 00 7C 15"); //414C91
        bindings = *pattern.get_first<Binding*>(1);
        pattern = hook::pattern("A3 ? ? ? ? 89 0D ? ? ? ? 66 89 3D ? ? ? ? 5F 5E 5D 5B C3"); //414DF4
        movement = *pattern.get_first<int32_t*>(1);

        // Start SDL and apply controller defaults after the optional Toy299.sav load (the original call is a no-op)
        pattern = hook::pattern("E8 ? ? ? ? E8 ? ? ? ? E8 ? ? ? ? 5E 5D 5B 81 C4 04 02 00 00 C3"); //48E96F
        injector::MakeCALL(pattern.get_first(5), ApplyProfileDefaults);

        pattern = hook::pattern("E8 ? ? ? ? 8B F0 83 FE FF 0F 84"); //49C923
        capture = injector::MakeCALL(pattern.get_first(0), Capture).get();
        pattern = hook::pattern("50 E8 ? ? ? ? 8B ? 24 18 8B F8 A1"); //49C4EF
        bindingName = injector::MakeCALL(pattern.get_first(1), BindingName).get();
        pattern = hook::pattern("E8 ? ? ? ? 83 C4 18 8B 54 24 10 8B 45 08"); //49C61C
        drawName = injector::MakeCALL(pattern.get_first(0), DrawBindingName).get();
        pattern = hook::pattern("A1 ? ? ? ? 56 85 C0 0F 84 E7 00 00 00 8B 44 24 24 57 8B 7C 24 2C"); //4B8CC0
        queueSprite = injector::auto_pointer(pattern.get_first(0));
        applyGamma = injector::GetBranchDestination(pattern.get_first(0xBD)).get(); // queueSprite's call for the sprite's color

        // The controls menu stores a captured key through Store alone
        pattern = hook::pattern("? E8 ? ? ? ? 56 E8 ? ? ? ? 8B ? ? ? ? ? C7 05 ? ? ? ? 1E 00 00 00 8B ? ? ? ? ? ? ? 56 E8"); //49C9B5
        injector::MakeNOP(pattern.get_first(1), 5); // call that removed every binding of the action
        injector::MakeNOP(pattern.get_first(7), 5); // call that removed the key from every binding
        add = injector::MakeCALL(pattern.get_first(37), Store).get(); // call that appended the key to the table

        // Operate the controls menu with the controller
        pattern = hook::pattern("3B E8 75 09 E8 ? ? ? ? 89 44 24 ?"); //43777E
        configure = injector::MakeCALL(pattern.get_first(4), Configure).get();
        uintptr_t configureAddress = (uintptr_t)configure; //49C420
        hook::range_pattern(configureAddress, configureAddress + 0x600, "E8 ? ? ? ? 83 C4 04 84 C0").for_each_result([](const hook::pattern_match& match) {
            keyPressed = injector::MakeCALL(match.get<void>(), KeyPressed).get(); // the menu's five key checks
        });
        pattern = hook::pattern("75 ? 68 ? ? ? ? 68 ? 00 00 00 68 A0 00 00 00 E8 ? ? ? ? 68 00 06 00 00 6A 01 53 68 ? ? ? ? 68 ? 00 00 00"); //49C6D6
        injector::WriteMemory(pattern.get_first(3), "ABto select, jump to change", true); // AB are the game's arrow glyphs
        injector::WriteMemory(pattern.get_first(31), "menu to accept, esc to cancel", true);
        // The jne leads to the text of a row that waits for an input: one line, and a second one in nine releases
        auto prompt = pattern.get_first<uint8_t>(2) + *pattern.get_first<int8_t>(1);
        injector::WriteMemory(prompt + 1, "press key/button or esc to unbind", true);
        if (prompt[20] == 0x68) injector::WriteMemory(prompt + 29, "", true);
    }

    /* Controller vibration, which the game still works out each frame and sends nowhere */
    if (enhanced && iniReader.ReadBoolean(INI_KEY, "ControllerVibration", true)) {
        pattern = hook::pattern("3B CB 74 22 8B 0D ? ? ? ? 03 C8 81 F9 68 01 00 00 89 0D ? ? ? ? 7E 12 C7 05 ? ? ? ? 2C 01 00 00 EB 06 89 1D"); //4A2B66
        vibrationTicks = *pattern.get_first<int32_t*>(6);
        injector::MakeNOP(pattern.get_first(0), 44); // the game's count, which Vibration keeps
        injector::MakeCALL(pattern.get_first(0), Vibration); // eax, ecx, edx and the flags are free here, and nothing stays on the stack

        // The vibration item of the PlayStation game's options menu, which sets and clears the save's vibration bit
        pattern = hook::pattern("8B 44 24 1C 83 F8 03 7D"); //437407
        injector::WriteMemory<uint8_t>(pattern.get_first(6), 4, true); // the last item that Down reaches: 3 -> 4
        pattern = hook::pattern("6A 00 83 ? 0E 68 ? ? ? ? ? E8 ? ? ? ? 68 00 06 00 00"); //43767C
        drawText = injector::MakeCALL(pattern.get_first(11), DrawItemNames).get();
        pattern = hook::pattern("68 EF 00 00 00 E8 ? ? ? ? 83 C4 10 A1 ? ? ? ? C1 E0 08 3B E8 0F 85 ? ? ? ? E8 ? ? ? ? E9"); //437A0C
        drawTile = injector::GetBranchDestination(pattern.get_first(5)).get();
        itemY = *pattern.get_first<uint32_t*>(14);
        injector::MakeNOP(pattern.get_first(13), 8); // mov eax,[the fourth item's row]; shl eax,8
        injector::WriteMemory<uint8_t>(pattern.get_first(13), 0x55, true); // push ebp: the cursor's row times 256
        injector::MakeCALL(pattern.get_first(14), VibrationScreen); // ecx, edx and the flags are free here
        pattern = hook::pattern("C6 05 ? ? ? ? C0 C6 05 ? ? ? ? ? C6 05 ? ? ? ? ? E8"); //49D973
        options = *pattern.get_first<uint8_t*>(2);
        startOptions = pattern.get_first<uint8_t>(6);
        *options = 0x80; // the bit of a game folder without Toy200.sav
    }

    if (iniReader.ReadBoolean(INI_KEY, "CancelOpensSpecialPauseMenu", false)) {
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
