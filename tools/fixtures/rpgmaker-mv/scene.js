"use strict";

const fs = require("fs");
const path = require("path");
const width = 800;
const height = 600;
const legend = ["Undecided", "Wind", "Water", "Dawn", "Returned"];
const colors = ["#243c54", "#225c55", "#584571", "#583c25", "#542f39"];

function trace(event, details = {}) {
    fs.appendFileSync(process.env.VN_MV_TRACE, JSON.stringify({event, ...details}) + "\n");
}

function canvasLayout() {
    const canvas = Graphics._canvas.getBoundingClientRect();
    return {canvas: [canvas.left, canvas.top, canvas.width, canvas.height], dpr: devicePixelRatio};
}

function command(code, indent, ...parameters) {
    return {code, indent, parameters};
}

const choices = ["Wind forecast", "Water levels", "Dawn departure"];
const eventProgram = [
    command(101, 0, "", 0, 0, 2),
    command(401, 0, "\\>The causeway opens in forty minutes.\\<"),
    command(401, 0, "\\>Which report should I put in the morning log?\\<"),
    command(102, 0, choices, -2, 0, 1, 0),
    ...choices.flatMap((name, index) => [
        command(402, 0, index, name),
        command(355, 1, "SceneManager._scene.acceptBranch(" + (index + 1) + ");"),
    ]),
    command(403, 0),
    command(355, 1, "SceneManager._scene.acceptBranch(4);"),
    command(404, 0),
    command(0, 0),
];

class CausewayScene extends Scene_Base {
    create() {
        super.create();
        const emptyVehicle = {startMapId: 0, startX: 0, startY: 0, characterName: "", characterIndex: 0};
        $dataSystem = {
            locale: "en_US",
            currencyUnit: "",
            windowTone: [0, 0, 0, 0],
            boat: {...emptyVehicle},
            ship: {...emptyVehicle},
            airship: {...emptyVehicle},
            sounds: Array.from({length: 24}, () => ({name: "", volume: 0, pitch: 100, pan: 0})),
        };
        DataManager.createGameObjects();

        this.art = new Bitmap(width, height);
        this.addChild(new Sprite(this.art));
        this.paint(0);

        this.createWindowLayer();
        this.message = new Window_Message();
        this.addWindow(this.message);
        for (const child of this.message.subWindows()) {
            this.addWindow(child);
        }
        this.choices = this.message._choiceWindow;
        this.interpreter = new Game_Interpreter();
        this.interpreter.setup(eventProgram, 0);
        this.openCount = 0;
        this.wasOpen = false;
    }

    paint(branch) {
        this.art.fillAll("#111b29");
        this.art.fillRect(0, 62, width, 212, colors[branch]);
        this.art.fillRect(0, 274, width, 7, "#a6cac3");
        this.art.fillRect(0, 281, width, 12, "#243543");
        this.art.fontFace = "Arial";
        this.art.textColor = "#e3f0ed";
        this.art.fontSize = 29;
        this.art.drawText("CAUSEWAY DISPATCH", 31, 12, 600, 39, "left");
        this.art.fontSize = 19;
        this.art.drawText("Morning log / " + legend[branch], 565, 12, 212, 39, "right");
        this.art.drawText("E. Vale, watch recorder", 31, 302, 580, 32, "left");
    }

    start() {
        super.start();
        const renderer = Graphics._renderer;
        const gl = renderer && renderer.gl;
        const info = gl && gl.getExtension("WEBGL_debug_renderer_info");
        trace("ready", {
            ...canvasLayout(),
            engine: "RPG Maker MV Community CoreScript v1.3b",
            pixi: PIXI.VERSION,
            chromium: process.versions.chromium,
            mode: gl ? "webgl" : (renderer instanceof PIXI.CanvasRenderer ? "canvas" : "unknown"),
            renderer: gl && gl.getParameter(info ? info.UNMASKED_RENDERER_WEBGL : gl.RENDERER),
            profile: nw.App.dataPath,
            logical: [Graphics.width, Graphics.height],
        });
    }

    acceptBranch(branch) {
        this.paint(branch);
        trace("branch", {branch, choice: legend[branch]});
    }

    update() {
        this.interpreter.update();
        super.update();
        const open = this.choices.active && this.choices.isOpen();
        if (open && !this.wasOpen) {
            const targets = choices.map((_, index) => {
                const item = this.choices.itemRect(index);
                return [
                    this.choices.x + this.choices.padding + item.x + Math.floor(item.width / 2),
                    this.choices.y + this.choices.padding + item.y + Math.floor(item.height / 2),
                ];
            });
            trace("choices-open", {sequence: ++this.openCount, targets});
        }
        this.wasOpen = open;
        if (!this.interpreter.isRunning() && !this.message.isClosing() && !this.choices.isClosing()) {
            this.interpreter.setup(eventProgram, 0);
        }
    }
}

window.addEventListener("error", event => trace("error", {message: event.message, stack: event.error?.stack}));
window.addEventListener("unhandledrejection", event => trace("error", {message: String(event.reason)}));
for (const kind of ["mousemove", "mousedown", "mouseup", "contextmenu"]) {
    document.addEventListener(kind, event => trace(kind, {
        x: Graphics.pageToCanvasX(event.pageX),
        y: Graphics.pageToCanvasY(event.pageY),
        button: event.button,
        trusted: event.isTrusted,
    }), true);
}

window.addEventListener("load", () => {
    const profile = path.resolve(nw.App.dataPath);
    const expected = path.resolve(process.env.VN_MV_PROFILE);
    const relative = path.relative(expected, profile);
    if (relative.startsWith("..") || path.isAbsolute(relative)) {
        trace("error", {message: "NW.js profile differs from the isolated profile", profile});
        nw.App.quit();
        return;
    }
    const reportEngineError = SceneManager.catchException;
    SceneManager.catchException = function(error) {
        trace("error", {message: error.message, stack: error.stack});
        return reportEngineError.call(this, error);
    };
    const reportLoadError = Graphics.printLoadingError;
    Graphics.printLoadingError = function(url) {
        trace("error", {message: "MV could not load an original fixture resource", url});
        return reportLoadError.call(this, url);
    };
    SceneManager._screenWidth = SceneManager._boxWidth = width;
    SceneManager._screenHeight = SceneManager._boxHeight = height;
    SceneManager.run(CausewayScene);
    if (!Graphics._renderer) {
        trace("error", {message: "MV did not create a Pixi renderer"});
        nw.App.quit();
        return;
    }
    window.addEventListener("resize", () => trace("layout", canvasLayout()));
    trace("initialized", {pixi: PIXI.VERSION, mode: Graphics._renderer.gl ? "webgl" : "canvas", profile});
});
