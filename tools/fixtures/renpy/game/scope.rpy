# Self-authored 4:3 composition with a 16:9 picture. The black bands are
# ordinary game pixels and become interactive as the scene changes.
init python:
    fixture_scope_orders = [
        (1, "航海日誌", 48, 9, 176, 54),
        (5, "出航する", 424, 699, 176, 60),
        (9, "海図を開く", 808, 699, 194, 60),
    ]

    def sample_scope(mode):
        image = "scope-{}.png".format(mode)
        path = os.path.join(os.path.dirname(fixture_trace_path), image)
        renpy.screenshot(path)
        trace_fixture("scope-sampled", mode=mode, image=image, saved=os.path.isfile(path))

screen fixture_scope_room():
    default mode = 0
    default selection = 0
    on "show" action Function(trace_fixture, "ready", engine=renpy.version_string, width=1024, height=768, artwork=[0, 96, 1024, 672], renderer=renpy.get_renderer_info().get("renderer", "unknown"))
    if fixture_seconds:
        timer fixture_seconds action Quit(confirm=False)
    key "K_F2" action [SetScreenVariable("mode", (mode + 1) % 3), Function(trace_fixture, "scope-layer", mode=(mode + 1) % 3)]
    key "K_F4" action Function(sample_scope, mode)
    add Solid("#030408")
    add "fixture-harbor.png" xpos 0 ypos 96
    # Mark the artwork's first and last scanlines and their surroundings.
    add Solid("#5bc7aa", xysize=(148, 4)) xpos 100 ypos 96
    add Solid("#edaa66", xysize=(152, 4)) xpos 740 ypos 668
    if mode:
        text fixture_annotated(fixture_page[0], True) style "fixture_vertical" xpos 27 ypos 107
        text fixture_annotated(fixture_page[1], True) style "fixture_vertical" xpos 950 ypos 132
        text "夜が明けるまで、あと一刻。" style "fixture_ink" xpos 315 ypos 629
    if mode == 2:
        for number, label, x, y, width, height in fixture_scope_orders:
            button:
                xpos x
                ypos y
                xysize (width, height)
                padding (0, 0)
                background Solid("#234854")
                hover_background Solid("#365763")
                action [SetScreenVariable("selection", number), Function(trace_fixture, "scope-order", order=number)]
                text label:
                    font "_WenQuanYiMicroHei.woff2"
                    size 21
                    color "#ffe8cd"
                    xalign 0.5
                    yalign 0.5
        if selection:
            text str(selection) size 22 color "#d0c197" xpos 726 ypos 723
    add FixtureInputObserver()
