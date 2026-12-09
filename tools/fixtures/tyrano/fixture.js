(() => {
    "use strict";

    const fs = require("node:fs");
    const path = require("node:path");
    const width = 800;
    const height = 600;
    const tracePath = process.env.VN_FIXTURE_LOG;
    let draw = () => {};
    let caption;
    let ready = false;

    function trace(event, fields = {}) {
        if (tracePath) {
            fs.appendFileSync(tracePath, JSON.stringify({
                event, ...fields, time_ms: performance.now(), renderer_pid: process.pid,
            }) + "\n", "utf8");
        }
    }

    function createDrawing(canvas) {
        const gl = canvas.getContext("webgl2", {alpha: false, antialias: false, preserveDrawingBuffer: true});
        if (!gl) {
            throw new Error("The original scene could not initialize WebGL2");
        }
        const sources = [
            [gl.VERTEX_SHADER, `#version 300 es
                void main() {
                    vec2 corner = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
                    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
                }`],
            [gl.FRAGMENT_SHADER, `#version 300 es
                precision highp float;
                uniform float signal;
                out vec4 color;
                void main() {
                    vec2 uv = gl_FragCoord.xy / vec2(800.0, 600.0);
                    vec3 sky = mix(vec3(.21,.32,.39), vec3(.09,.15,.24), uv.y);
                    vec3 water = vec3(.12,.25,.31) + .02 * sin(180.0*uv.y + sin(14.0*uv.x));
                    vec3 scene = mix(water, sky, step(.43, uv.y));
                    float sun = 1.0 - smoothstep(.075,.078,length((uv-vec2(.77,.68))*vec2(1.33,1.0)));
                    scene = mix(scene, vec3(.75,.60,.41), sun);
                    float pier = step(.19, uv.x)*step(uv.x,.66)*step(.39,uv.y)*step(uv.y,.415);
                    scene = mix(scene, vec3(.09,.14,.20), pier);
                    float signalBand = step(.075,uv.x)*step(uv.x,.925)*step(.854,uv.y)*step(uv.y,.905);
                    vec3 lit = vec3(.30+.055*signal,.48-.019*signal,.58-.025*signal);
                    color = vec4(mix(scene,lit,signalBand),1.0);
                }`],
        ];
        const program = gl.createProgram();
        for (const [kind, code] of sources) {
            const shader = gl.createShader(kind);
            gl.shaderSource(shader, code);
            gl.compileShader(shader);
            if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) {
                throw new Error(gl.getShaderInfoLog(shader));
            }
            gl.attachShader(program, shader);
            gl.deleteShader(shader);
        }
        gl.linkProgram(program);
        if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
            throw new Error(gl.getProgramInfoLog(program));
        }
        gl.useProgram(program);
        const signal = gl.getUniformLocation(program, "signal");
        const debug = gl.getExtension("WEBGL_debug_renderer_info");
        trace("webgl", {
            version: gl.getParameter(gl.VERSION),
            renderer: debug ? gl.getParameter(debug.UNMASKED_RENDERER_WEBGL) : gl.getParameter(gl.RENDERER),
        });
        return (target) => {
            gl.viewport(0, 0, canvas.width, canvas.height);
            gl.uniform1f(signal, target);
            gl.drawArrays(gl.TRIANGLES, 0, 3);
            gl.finish();
        };
    }

    function begin() {
        const base = TYRANO.kag.layer.getLayer("base", "fore").get(0);
        const canvas = document.createElement("canvas");
        canvas.className = "fixture-art";
        canvas.width = width;
        canvas.height = height;
        base.append(canvas);
        draw = createDrawing(canvas);
        draw(0);

        const title = document.createElement("div");
        title.className = "fixture-title";
        title.textContent = "Signal Room / TyranoScript V603b";
        base.append(title);
        caption = document.createElement("div");
        caption.className = "fixture-caption";
        caption.textContent = "Mio / The lamps between the platforms stayed on until dawn.";
        base.append(caption);
    }

    function signalReady() {
        if (ready) {
            return;
        }
        ready = true;
        const profile = path.resolve(nw.App.dataPath);
        const expected = path.resolve(process.env.VN_FIXTURE_PROFILE);
        const relative = path.relative(expected, profile);
        if (relative.startsWith("..") || path.isAbsolute(relative)) {
            trace("error", {message: "NW.js dataPath is outside this fixture profile", profile});
            nw.App.quit();
            return;
        }
        const stage = document.getElementById("tyrano_base").getBoundingClientRect();
        trace("ready", {
            engine: "TyranoScript V603b", nw: process.versions.nw, chromium: process.versions.chromium,
            profile, dpr: devicePixelRatio, stage: [stage.width, stage.height],
            viewport: [width, height], frame: [innerWidth, innerHeight],
        });
        const appWindow = nw.Window.get();
        appWindow.show();
        appWindow.focus();
    }

    function select(target) {
        caption.textContent = "Mio / Logged signal " + target + ". Leave the field lamp on a little longer.";
        draw(target);
        trace("target", {target});
    }

    function pointer(event) {
        const stage = document.getElementById("tyrano_base").getBoundingClientRect();
        const x = (event.clientX - stage.left) * width / stage.width;
        const y = (event.clientY - stage.top) * height / stage.height;
        trace(event.type, {x: Math.round(x), y: Math.round(y), button: event.button, buttons: event.buttons});
    }

    window.addEventListener("error", (event) => trace("script-error", {
        message: event.message, stack: event.error && event.error.stack,
    }));
    window.addEventListener("unhandledrejection", (event) => trace("script-rejection", {
        message: String(event.reason), stack: event.reason && event.reason.stack,
    }));
    window.addEventListener("mousedown", pointer, true);
    window.addEventListener("mouseup", pointer, true);
    if (process.env.VN_FIXTURE_LOG_MOTION === "1") {
        window.addEventListener("mousemove", pointer, true);
    }
    const duration = Number(process.env.VN_FIXTURE_DURATION || 0);
    if (duration > 0) {
        setTimeout(() => nw.App.quit(), duration * 1000);
    }
    window.fixture = {begin, ready: signalReady, select};
})();
