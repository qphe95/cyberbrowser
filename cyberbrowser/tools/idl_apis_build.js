// tools/idl_apis_build.js: src/browser/idl_apis.js from tools/idl_gen.js's output and src/browser/idl_apis_impl.js
'use strict';
const fs = require('fs'), cp = require('child_process'), path = require('path');
const root = path.join(__dirname, '..'), wpt = process.env.WPT || 'C:/Users/qingping/cb_conformance/wpt';
const BUNDLES = {
    idl_apis: { idls: ['speech-api', 'notifications', 'media-capabilities', 'mediasession'], impl: 'idl_apis_impl.js', extraNames: ['speechSynthesis', 'nav:mediaCapabilities', 'nav:mediaSession'], guard: "typeof global.Notification === 'function' && typeof global.SpeechSynthesisUtterance === 'function'" },
    idl_apis2: { idls: ['geolocation', 'touch-events', 'clipboard-apis', 'credential-management', 'payment-request', 'presentation-api', 'web-nfc', 'entries-api',
        'compute-pressure', 'shape-detection-api', 'background-fetch', 'contact-picker', 'idle-detection', 'screen-wake-lock', 'keyboard-lock', 'keyboard-map', 'generic-sensor',
        'accelerometer', 'gyroscope', 'magnetometer', 'orientation-sensor', 'ambient-light', 'battery-status', 'remote-playback', 'serial', 'push-api',
        'storage-buckets', 'badging'], impl: 'idl_apis2_impl.js', drop: ['TouchEvent'], extraNames: ['nav:serial', 'nav:presentation', 'nav:credentials', 'nav:wakeLock', 'nav:clipboard', 'nav:geolocation', 'nav:keyboard', 'WebNFCTest'], guard: "typeof global.NDEFReader === 'function'" },
    webrtc: { idls: ['mediacapture-streams', 'webrtc', 'mediastream-recording', 'screen-capture', 'webrtc-ice', 'mediacapture-fromelement'], impl: ['webrtc_impl.js', 'webrtc_impl5.js', 'webrtc_impl2.js', 'webrtc_impl4.js', 'webrtc_impl3.js', 'webrtc_impl6.js'], extraNames: ['nav:mediaDevices', 'ImageCaptureTest', 'MediaStreamTrackGenerator', 'VideoTrackGenerator', 'MediaStreamTrackProcessor'], guard: "typeof global.RTCPeerConnection === 'function'" },
    webaudio: { idls: ['webaudio'], impl: ['webaudio_impl.js', 'webaudio_impl2.js'], extraNames: ['-webkitAudioContext'], guard: "typeof global.AudioBuffer === 'function'" },
    idl_apis3: { idls: ['webxr', 'webxr-ar-module', 'webxr-depth-sensing', 'webxr-dom-overlays', 'webxr-gamepads-module', 'webxr-hand-input', 'webxr-hit-test',
        'webxr-lighting-estimation', 'webxr-plane-detection', 'webxrlayers', 'webmidi', 'document-picture-in-picture', 'eyedropper-api',
        'handwriting-recognition', 'ink-enhancement', 'local-font-access', 'window-management', 'web-otp', 'digital-goods', 'virtual-keyboard',
        'captured-mouse-events', 'mediacapture-handle-actions', 'mediacapture-region', 'web-app-launch', 'fedcm', 'anchors', 'bluetooth', 'bluetooth-scanning', 'usb', 'hid', 'webtransport',
        'gamepad', 'gamepad-extensions', 'webauthn', 'content-index', 'screen-orientation', 'image-capture', 'picture-in-picture',
        'media-playback-quality', 'audio-session', 'proximity', 'periodic-background-sync', 'orientation-event', 'requestidlecallback',
        'resize-observer', 'media-source', 'webrtc-encoded-transform', 'mediacapture-transform', 'web-animations-2',
        'css-animation-worklet', 'text-detection-api', 'fenced-frame', 'digital-credentials',
        'edit-context', 'long-animation-frames', 'soft-navigations', 'window-controls-overlay', 'background-sync', 'font-metrics-api', 'autofill-event', 'input-device-capabilities', 'keyboard-map', 'device-posture', 'datacue', 'css-viewport', 'mediacapture-extensions', 'scroll-to-text-fragment', 'svg-paths', 'webrtc-identity', 'real-world-meshing', 'body-tracking', 'webxr-webgpu-binding', 'attribution', 'animation-triggers', 'crash-reporting', 'cross-origin-storage', 'container-timing', 'element-capture', 'is-input-pending', 'login-status', 'managed-configuration', 'manifest-incubations', 'pointer-animations', 'raw-camera-access', 'saa-non-cookie-storage', 'sub-apps.tentative', 'web-based-payment-handler', 'mediaqueries-5', 'css-color-5'],
        impl: 'idl_apis3_impl.js', extraNames: ['nav:usb', 'nav:hid', 'nav:bluetooth', 'documentPictureInPicture', 'nav:xr', 'nav:virtualKeyboard', 'nav:scheduling', 'nav:audioSession', 'nav:devicePosture'],
        /* (interfaces of those files the engine has natively: theirs kept, not this bundle's) */
        /* (EditContext too, its methods unimplemented: Google Docs, seeing the interface, typed through it and threw) */
        drop: ['EditContext', 'TextUpdateEvent', 'TextFormatUpdateEvent', 'CharacterBoundsUpdateEvent', 'TextFormat', 'GamepadEvent', 'MediaMetadata', 'DeviceOrientationEvent', 'DeviceMotionEvent', 'ResizeObserver', 'MediaSource', 'SourceBuffer',
               'ManagedMediaSource', 'AnimationPlaybackEvent', 'HTMLFencedFrameElement', 'HTMLCameraElement', 'HTMLMicrophoneElement', 'HTMLUserMediaElement', 'SVGPathElement', 'CSSFunctionRule', 'CSSFunctionDescriptors', 'CSSFunctionDeclarations', 'CSSMixinRule', 'PreferenceManager', 'PreferenceObject'], guard: "typeof global.XRSession === 'function'" }
};
const which = process.argv[2] || 'idl_apis', B = BUNDLES[which];
const gen = path.join(root, 'build-layout', which + '_gen.js');
cp.execFileSync('node', [path.join(__dirname, 'idl_gen.js'), wpt + '/resources/webidl2/lib/webidl2.js', gen,
    ...B.idls.map(n => wpt + '/interfaces/' + n + '.idl')], { stdio: 'inherit' });
/* (the bundle's drop list: those interfaces out of its definitions) */
if (B.drop) {
    const g = fs.readFileSync(gen, 'utf8'), m = /var __cyberIdlDefs = (.*);/.exec(g);
    const kept = JSON.parse(m[1]).filter(d => B.drop.indexOf(d.name) < 0);
    fs.writeFileSync(gen, g.replace(m[0], () => 'var __cyberIdlDefs = ' + JSON.stringify(kept) + ';'));
}
const out = "/* idl_apis.js - generated by tools/idl_apis_build.js: interfaces from WPT's interfaces/*.idl (tools/idl_gen.js) with\n" +
    " * idl_apis_impl.js's behaviour.  Installed by platform_api_install (fn(global, window)). */\n" +
    "(function (global, win) {\n'use strict';\nif (" + B.guard + ") return;\n" +
    fs.readFileSync(gen, 'utf8') + '\n' + [].concat(B.impl).map(f => fs.readFileSync(path.join(root, 'src/browser', f), 'utf8')).join(String.fromCharCode(10)) +
    "\n})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);\n";
fs.writeFileSync(path.join(root, 'src/browser', which + '.js'), out);
/* (the names a window gets: platform_api.c makes them lazy, the bundle run when one is first touched) */
const defs = JSON.parse(/var __cyberIdlDefs = (.*);/.exec(fs.readFileSync(gen, 'utf8'))[1]);
const names = defs.filter(d => d.exposed.indexOf('Window') >= 0 || d.exposed.indexOf('*') >= 0).map(d => d.name).concat(B.extraNames || []);
fs.writeFileSync(path.join(root, 'src/browser', which + '_names.inc'), JSON.stringify(names.join(' ')) + String.fromCharCode(10));
console.log(which + '.js', out.length);
