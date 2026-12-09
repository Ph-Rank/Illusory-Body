extends Control

const DIALOGUE = [
	"Mara  /  The light on the far shore came on before dusk.",
	"Lin  /  Maybe it was waiting for the tide to pass.",
	"Mara  /  Write that down next to the second signal.",
	"Lin  /  There is still room under yesterday's entry.",
	"Mara  /  Then leave the bottom line empty for morning."
]
const LAMPS = [Color("#66869d"), Color("#d28d79"), Color("#78a78d"), Color("#b285b5"), Color("#dbc16d")]

var trace_file: FileAccess
var log_motion := false
var line_index := 0
var last_target := 0
var panel := "dialogue"


func _ready() -> void:
	var trace_path := ""
	var duration := 0
	for arg in OS.get_cmdline_user_args():
		if arg.begins_with("--trace="):
			trace_path = arg.trim_prefix("--trace=")
		elif arg.begins_with("--duration="):
			duration = arg.trim_prefix("--duration=").to_int()
		elif arg == "--motion":
			log_motion = true
	if not trace_path.is_empty():
		trace_file = FileAccess.open(trace_path, FileAccess.WRITE)
		if trace_file == null:
			push_error("Cannot open the fixture trace file")
			get_tree().quit(2)
			return
	get_window().title = "VN Engine Fixture [Godot]"
	var button_normal := StyleBoxFlat.new()
	button_normal.bg_color = Color("#253f54")
	button_normal.border_color = Color("#7895a1")
	button_normal.set_border_width_all(1)
	var button_hover := button_normal.duplicate() as StyleBoxFlat
	button_hover.bg_color = Color("#446c72")
	for index in range(9):
		var button := Button.new()
		button.text = str(index + 1)
		button.position = Vector2(138 + index % 3 * 240, 101 + floori(index / 3.0) * 180)
		button.size = Vector2(44, 38)
		button.focus_mode = Control.FOCUS_NONE
		button.add_theme_stylebox_override("normal", button_normal)
		button.add_theme_stylebox_override("hover", button_hover)
		button.add_theme_stylebox_override("pressed", button_hover)
		button.pressed.connect(select_target.bind(index + 1))
		if log_motion:
			button.mouse_entered.connect(trace_hover.bind(index + 1, true))
			button.mouse_exited.connect(trace_hover.bind(index + 1, false))
		add_child(button)
	if duration > 0:
		get_tree().create_timer(duration).timeout.connect(finish)
	trace("ready", {
		"renderer": RenderingServer.get_current_rendering_method(),
		"driver": RenderingServer.get_current_rendering_driver_name(),
		"adapter": RenderingServer.get_video_adapter_name(),
		"viewport": [size.x, size.y],
		"window": [get_window().size.x, get_window().size.y],
		"user_data": ProjectSettings.globalize_path("user://"),
	})


func trace(event: String, fields: Dictionary = {}) -> void:
	if trace_file == null:
		return
	var data := fields.duplicate()
	data["event"] = event
	data["tick_ms"] = Time.get_ticks_msec()
	data["pid"] = OS.get_process_id()
	trace_file.store_line(JSON.stringify(data))
	trace_file.flush()


func finish() -> void:
	trace("auto-exit")
	get_tree().quit()


func select_target(target: int) -> void:
	last_target = target
	panel = "dialogue"
	line_index = (line_index + 1) % DIALOGUE.size()
	trace("target", {"target": target})
	queue_redraw()


func set_panel(next_panel: String) -> void:
	panel = next_panel
	trace("panel", {"name": panel})


func trace_hover(target: int, inside: bool) -> void:
	trace("hover-enter" if inside else "hover-exit", {"target": target})


func _input(event: InputEvent) -> void:
	if event is InputEventMouseButton:
		trace("mouse-down" if event.pressed else "mouse-up",
			{"x": event.position.x, "y": event.position.y, "button": event.button_index})
		if event.button_index == MOUSE_BUTTON_RIGHT and not event.pressed:
			set_panel("dialogue" if panel == "menu" else "menu")
		elif event.button_index == MOUSE_BUTTON_WHEEL_UP and event.pressed:
			set_panel("backlog")
		elif event.button_index == MOUSE_BUTTON_WHEEL_DOWN and event.pressed:
			set_panel("dialogue")
		queue_redraw()
	elif event is InputEventMouseMotion and log_motion:
		trace("motion", {"x": event.position.x, "y": event.position.y})
	elif event is InputEventKey:
		trace("key-down" if event.pressed else "key-up", {"key": event.physical_keycode})
		if event.pressed and not event.echo:
			match event.physical_keycode:
				KEY_SPACE:
					select_target(0)
				KEY_F1:
					panel = "dialogue" if panel == "backlog" else "backlog"
				KEY_ESCAPE:
					panel = "dialogue"
			queue_redraw()


func _draw() -> void:
	var font := get_theme_default_font()
	draw_rect(Rect2(0, 0, 800, 600), Color("#1b2b42"))
	draw_rect(Rect2(0, 330, 800, 270), Color("#294655"))
	for ripple in range(16):
		var x := float(ripple * 53)
		var y := float(342 + (ripple % 5) * 25)
		draw_line(Vector2(x, y), Vector2(x + 38, y), Color("#416370"), 1)
	draw_circle(Vector2(650, 219), 64, Color("#caa775"))
	draw_colored_polygon(PackedVector2Array([
		Vector2(300, 391), Vector2(800, 344), Vector2(800, 444), Vector2(300, 444)
	]), Color("#263644"))
	draw_rect(Rect2(554, 244, 28, 106), Color("#16262f"))
	draw_rect(Rect2(550, 226, 36, 23), Color("#edbb76"))
	draw_rect(Rect2(17, 16, 766, 43), Color("#142335"))
	draw_string(font, Vector2(30, 43), "Halcyon Signal  /  Godot", HORIZONTAL_ALIGNMENT_LEFT, -1, 23, Color("#f0e9d3"))
	draw_rect(Rect2(83, 65, 634, 22), LAMPS[line_index])

	var line: String = DIALOGUE[line_index]
	var panel_color := Color("#152438")
	match panel:
		"menu":
			line = "Menu  /  Resume reading"
			panel_color = Color("#344b62")
		"backlog":
			line = "Backlog  /  " + DIALOGUE[maxi(line_index - 1, 0)]
			panel_color = Color("#325456")
	draw_rect(Rect2(17, 512, 766, 72), panel_color)
	draw_string(font, Vector2(33, 540), line, HORIZONTAL_ALIGNMENT_LEFT, -1, 20, Color("#f0e9d3"))
	var status := "F1 or wheel  /  Backlog       Right click  /  Menu       Latest target  /  %d" % last_target
	draw_string(font, Vector2(33, 566), status, HORIZONTAL_ALIGNMENT_LEFT, -1, 15, Color("#adc2cc"))
