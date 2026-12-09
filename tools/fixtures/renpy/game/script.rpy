define config.name = "VN Engine Fixture - RenPy"
define config.window_title = "VN Engine Fixture [RenPy]"
init -10 python:
    import os
    fixture_scope = os.environ.get("VN_FIXTURE_LAYOUT") == "scope"

define config.screen_width = 1024 if fixture_scope else 800
define config.screen_height = 768 if fixture_scope else 600
define config.save_directory = None
define config.developer = False
define config.check_conflicting_properties = True
define config.quit_action = Quit(confirm=False)

style fixture_ruby is default:
    font "_WenQuanYiMicroHei.woff2"
    size 11
    yoffset -18
    color "#ffdf91"
    outlines [(1, "#272535", 0, 0)]

style fixture_ink is default:
    font "_WenQuanYiMicroHei.woff2"
    size 24
    color "#fff3df"
    outlines [(1, "#272535", 0, 0)]
    ruby_style style.fixture_ruby
    line_leading 12

style fixture_vertical is fixture_ink:
    vertical True

init python:
    import json
    import os
    import time
    import pygame_sdl2 as pygame

    fixture_trace_path = os.environ.get("VN_FIXTURE_LOG")
    fixture_seconds = int(os.environ.get("VN_FIXTURE_DURATION", "0"))
    fixture_lines = (
        "The painted station clock was running early again. I wondered whether the tide knew.",
        "A slip of paper waited under the lamp. Its penciled letters crossed the grain.",
        "The last tram left an amber streak behind the glass, then the platform was still.",
        "Our names were printed in small type beside the word 'Reserved'.",
    )
    fixture_page = (
        ("桟橋", "さんばし", "の先で、小さな灯が揺れた。"),
        ("潮風", "しおかぜ", "の向こうから、船の鈴が鳴る。"),
        ("海図", "かいず", "を閉じて、光の方へ歩き出す。"),
    )

    def fixture_annotated(line, ruby):
        word, reading, rest = line
        return ("{rb}" + word + "{/rb}{rt}" + reading + "{/rt}" if ruby else word) + rest

    def sample_ink_layer(mode, ruby):
        if not fixture_trace_path or not mode:
            return
        name = "ink-{}-{}.png".format(mode, int(ruby))
        path = os.path.join(os.path.dirname(fixture_trace_path), name)
        renpy.screenshot(path)
        trace_fixture("ink-sampled", mode=mode, ruby=ruby, image=name, saved=os.path.isfile(path))

    def trace_fixture(event, **fields):
        if not fixture_trace_path:
            return
        record = {"event": event, "time_ns": time.monotonic_ns(), "pid": os.getpid()}
        record.update(fields)
        with open(fixture_trace_path, "a", encoding="utf-8") as output:
            output.write(json.dumps(record, ensure_ascii=False) + "\n")

    class FixtureInputObserver(renpy.Displayable):
        def render(self, width, height, st, at):
            return renpy.Render(config.screen_width, config.screen_height)

        def event(self, ev, x, y, st):
            # Observe SDL events without consuming them. Activation of a UI widget is logged separately.
            if ev.type in (pygame.MOUSEBUTTONDOWN, pygame.MOUSEBUTTONUP):
                kind = "mouse-down" if ev.type == pygame.MOUSEBUTTONDOWN else "mouse-up"
                trace_fixture(kind, x=round(x, 3), y=round(y, 3), button=ev.button, raw_pos=getattr(ev, "pos", None), mouse_pos=pygame.mouse.get_pos())
            elif ev.type == pygame.MOUSEMOTION and os.environ.get("VN_FIXTURE_LOG_MOTION"):
                trace_fixture("motion", x=round(x, 3), y=round(y, 3), raw_pos=getattr(ev, "pos", None),
                    mouse_pos=pygame.mouse.get_pos())
            elif ev.type == getattr(pygame, "MOUSEWHEEL", -1):
                trace_fixture("wheel", x=round(x, 3), y=round(y, 3),
                    dx=getattr(ev, "x", 0), dy=getattr(ev, "y", 0))
            elif ev.type in (pygame.KEYDOWN, pygame.KEYUP):
                trace_fixture("key-down" if ev.type == pygame.KEYDOWN else "key-up", key=ev.key)
            return None

screen fixture_room():
    default line_index = 0
    default panel = "dialogue"
    default full_text = False
    default ink_layer = 0
    default show_ruby = True
    default latest = "No target pressed"
    default latest_target = 0

    on "show" action Function(trace_fixture, "ready", engine=renpy.version_string, width=800, height=600, engine_window_size=renpy.get_physical_size(), renderer=renpy.get_renderer_info().get("renderer", "unknown"))
    if fixture_seconds:
        timer fixture_seconds action [Function(trace_fixture, "auto-exit"), Quit(confirm=False)]

    key "K_F1" action [ToggleScreenVariable("full_text"), Function(trace_fixture, "toggle-nvl")]
    key "K_F2" action [Function(trace_fixture, "ink-layer", mode=(ink_layer + 1) % 4), SetScreenVariable("ink_layer", (ink_layer + 1) % 4)]
    key "K_F3" action [Function(trace_fixture, "ink-ruby", visible=not show_ruby), ToggleScreenVariable("show_ruby")]
    key "K_F4" action Function(sample_ink_layer, ink_layer, show_ruby)
    key "K_SPACE" action [
        SetScreenVariable("line_index", (line_index + 1) % len(fixture_lines)),
        Function(trace_fixture, "advance", direction="keyboard")
    ]
    key "mouseup_3" action [
        SetScreenVariable("panel", "dialogue" if panel == "menu" else "menu"),
        Function(trace_fixture, "toggle-menu")
    ]
    key "mousedown_4" action [SetScreenVariable("panel", "backlog"), Function(trace_fixture, "backlog", source="wheel")]
    key "mousedown_5" action [SetScreenVariable("panel", "dialogue"), Function(trace_fixture, "close-backlog", source="wheel")]
    key "K_ESCAPE" action [SetScreenVariable("panel", "dialogue"), Function(trace_fixture, "dismiss")]

    add Solid("#182938")
    for band in range(30):
        add Solid("#{:02x}{:02x}{:02x}".format(19 + band, 31 + band, 50 + band * 2)):
            xpos 0
            ypos band * 20
            xysize (800, 20)

    for ray in range(28):
        add Transform(Solid("#537c90", xysize=(1, 290)), rotate=13):
            xpos (45 + ray * 22)
            ypos 78

    add Solid("#dbb272"):
        xpos 583
        ypos 111
        xysize (108, 123)

    for pole in range(12):
        add Solid("#18232e"):
            xpos (80 + pole * 41)
            ypos (313 + (pole % 7) * 3)
            xysize (4, 139 - (pole % 7) * 3)

    if panel == "dialogue":
        frame:
            xpos 16
            ypos (70 if full_text else 452)
            xsize 768
            ysize (510 if full_text else 128)
            background Solid("#152033ef")
            padding (16, 12)

            vbox:
                spacing 10
                text ("TIDE STATION  /  PAGE" if full_text else "TIDE STATION  /  DIALOGUE") size 14 color "#e1b471"
                if full_text:
                    for previous_line in fixture_lines:
                        text previous_line size 15 color "#b6c4d0" xmaximum 705
                text fixture_lines[line_index] size 19 color "#f4ead9" xmaximum 705
    else:
        frame:
            xpos 177
            ypos 148
            xysize (446, 298)
            background Solid("#1e2e48")
            padding (20, 20)

            vbox:
                spacing 14
                text ("MENU" if panel == "menu" else "BACKLOG") size 26 color "#ebc787"
                if panel == "backlog":
                    for previous_line in fixture_lines:
                        text previous_line size 14 color "#f4ead9" xmaximum 392
                else:
                    text "Resume    History    Preferences" size 18 color "#f4ead9"
                textbutton "Return" action [
                    SetScreenVariable("panel", "dialogue"),
                    Function(trace_fixture, "dismiss", source="button")
                ] text_size 15

    for index in range(9):
        $ test_x = 160 + (index % 3) * 240
        $ test_y = 120 + (index // 3) * 180
        textbutton str(index + 1):
            xpos test_x
            ypos test_y
            anchor (0.5, 0.5)
            xysize (36, 36)
            background Solid("#2d4c62ef")
            hover_background Solid("#457b80")
            action [
                Function(trace_fixture, "target", target=index + 1, center_x=test_x, center_y=test_y),
                SetScreenVariable("latest_target", index + 1),
                SetScreenVariable("latest", "Target {} activated".format(index + 1)),
                SetScreenVariable("line_index", (line_index + 1) % len(fixture_lines))
            ]
            text_size 16
            text_xalign 0.5
            text_yalign 0.5

    frame:
        xysize (800, 32)
        background Solid("#0e1828")
        padding (10, 3)
        text "REN'PY    F1 NVL / Space advance / RMB menu / Wheel backlog    " + latest size 14 color "#eacfa7"

    add Solid("#dbb272" if latest_target else "#537c90"):
        xpos 28
        ypos 36
        xysize (744, 24)

    if ink_layer:
        add "fixture-harbor.png"
        if ink_layer == 2:
            for row in range(3):
                text fixture_annotated(fixture_page[row], show_ruby) style "fixture_ink":
                    xpos (52 + row * 38)
                    ypos (82 + row * 168)
        elif ink_layer == 3:
            for column in range(3):
                text fixture_annotated(fixture_page[column], show_ruby) style "fixture_vertical":
                    xpos (690 - column * 248)
                    ypos (52 + column * 16)
    add FixtureInputObserver() at Transform(xpos=0, ypos=0)

label start:
    if fixture_scope:
        call screen fixture_scope_room
    else:
        call screen fixture_room
    return
