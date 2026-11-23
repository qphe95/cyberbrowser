/*
 * idl_apis3_impl.js - the interfaces tools/idl_gen.js makes of idl_apis3's IDL files (WebXR, Web MIDI, Bluetooth, USB,
 * HID, WebTransport and the rest) with no device or network behind them.  WebTransport: there is no HTTP/3 here, so a
 * session never connects; its ready and closed promises reject as a failed connection's do.
 * tools/idl_apis_build.js idl_apis3 makes idl_apis3.js of it.
 */
(function () {
var TE = function (m) { return new TypeError(m); };
var DE = function (name, m) { return new global.DOMException(m, name); };
var R = null;
var quiet = function (p) { p.catch(function () { }); return p; };
var impl = {
    WebTransportError: {
        parentArgs: function (a) { return [a.length > 0 && a[0] !== undefined ? String(a[0]) : '', 'WebTransportError']; },
        construct: function (self, a, s) {
            var o = a[1] === undefined || a[1] === null ? {} : a[1];
            s.source = o.source === undefined ? 'stream' : String(o.source);
            s.streamErrorCode = o.streamErrorCode === undefined || o.streamErrorCode === null ? null : o.streamErrorCode >>> 0;
        }
    },
    WebTransport: {
        construct: function (self, a, s) {
            var u;
            try { u = new global.URL(String(a[0])); } catch (e) { throw DE('SyntaxError', "Failed to construct 'WebTransport': The URL '" + a[0] + "' is invalid."); }
            if (u.protocol !== 'https:') throw DE('SyntaxError', "Failed to construct 'WebTransport': The URL's scheme must be 'https'.");
            if (u.hash) throw DE('SyntaxError', "Failed to construct 'WebTransport': The URL contains a fragment identifier.");
            var o = a[1] === undefined || a[1] === null ? {} : a[1];
            if (o.serverCertificateHashes !== undefined && o.allowPooling) throw DE('NotSupportedError', "Failed to construct 'WebTransport': serverCertificateHashes and allowPooling can't both be set.");
            var cc = o.congestionControl === undefined ? 'default' : String(o.congestionControl);
            s.reliability = 'pending';
            s.congestionControl = cc;
            s.anticipatedConcurrentIncomingUnidirectionalStreams = o.anticipatedConcurrentIncomingUnidirectionalStreams === undefined ? null : o.anticipatedConcurrentIncomingUnidirectionalStreams;
            s.anticipatedConcurrentIncomingBidirectionalStreams = o.anticipatedConcurrentIncomingBidirectionalStreams === undefined ? null : o.anticipatedConcurrentIncomingBidirectionalStreams;
            s.responseHeaders = null;
            s.protocol = '';
            s.state = 'connecting';
            var fail, failClosed, failDrain;
            s.ready = quiet(new Promise(function (res, rej) { fail = rej; }));
            s.closed = quiet(new Promise(function (res, rej) { failClosed = rej; }));
            s.draining = quiet(new Promise(function (res, rej) { failDrain = rej; }));
            var RS = global.ReadableStream, WS = global.WritableStream;
            s.incomingBidirectionalStreams = RS ? new RS() : null;
            s.incomingUnidirectionalStreams = RS ? new RS() : null;
            s.datagrams = R.create('WebTransportDatagramDuplexStream', {
                readable: RS ? new RS() : null, writable: WS ? new WS() : null, maxDatagramSize: 1024,
                incomingMaxAge: null, outgoingMaxAge: null, incomingHighWaterMark: 1, outgoingHighWaterMark: 1,
                incomingMaxBufferedDatagrams: 1, outgoingMaxBufferedDatagrams: 1
            });
            global.setTimeout(function () {
                if (s.state !== 'connecting') return;
                s.state = 'failed';
                var err = function () { return new global.WebTransportError('Opening handshake failed.', { source: 'session' }); };
                fail(err()); failClosed(err()); failDrain(err());
            }, 0);
        },
        static_get_supportsReliableOnly: function () { return false; },
        getStats: function (self, a, s) { return Promise.reject(DE('InvalidStateError', "Failed to execute 'getStats' on 'WebTransport': The session is not connected.")); },
        exportKeyingMaterial: function (self, a, s) { return Promise.reject(DE('InvalidStateError', "Failed to execute 'exportKeyingMaterial' on 'WebTransport': The session is not connected.")); },
        createBidirectionalStream: function (self, a, s) { return Promise.reject(DE('InvalidStateError', "Failed to execute 'createBidirectionalStream' on 'WebTransport': The session is not connected.")); },
        createUnidirectionalStream: function (self, a, s) { return Promise.reject(DE('InvalidStateError', "Failed to execute 'createUnidirectionalStream' on 'WebTransport': The session is not connected.")); },
        createSendGroup: function (self, a, s) {
            if (s.state === 'closed' || s.state === 'failed') throw DE('InvalidStateError', "Failed to execute 'createSendGroup' on 'WebTransport': The session is closed.");
            return R.create('WebTransportSendGroup', {});
        },
        close: function (self, a, s) { if (s.state === 'connecting') s.state = 'closed'; }
    },
    WebTransportDatagramDuplexStream: {
        createWritable: function (self, a, s) { return R.create('WebTransportDatagramsWritable', { sendGroup: null, sendOrder: 0 }); }
    }
};
/* ================================================================ WebUSB, with the WebUSB Testing API
 * (navigator.usb.test: fake devices, as the Chromium polyfill's behave) and no real devices behind it */
var USB_LIMIT = 32 * 1024 * 1024;
var USB_STATUS = ['ok', 'stall', 'babble'];
var USB_PROTECTED = [0x01, 0x03, 0x08, 0x0b, 0x0e, 0x10, 0xe0];
var usbState = { usb: null, devices: [], test: null, inited: false };
function usbStatus(v, what) {
    var s = String(v);
    if (USB_STATUS.indexOf(s) < 0) throw TE("Failed to construct '" + what + "': The provided value '" + s + "' is not a valid enum value of type USBTransferStatus.");
    return s;
}
function usbView(v, what) {
    if (v === undefined || v === null) return null;
    if (!(v instanceof global.DataView)) throw TE("Failed to construct '" + what + "': parameter 2 is not of type 'DataView'.");
    return v;
}
function usbBytesLen(v) {
    if (v === undefined || v === null) return 0;
    if (v instanceof ArrayBuffer) { try { return v.byteLength; } catch (e) { return 0; } }
    if (ArrayBuffer.isView(v)) { try { return v.byteLength; } catch (e) { return 0; } }
    throw TE('The provided value is not of type BufferSource.');
}
/* (encoded transforms: no RTP pipeline here to run one in, so none is made) */
impl.RTCRtpScriptTransform = { construct: function () { throw DE('NotSupportedError', "Failed to construct 'RTCRtpScriptTransform': Encoded transforms are not supported."); } };
/* Document Picture-in-Picture: the PiP window a popup of its own, its opener this window */
impl.DocumentPictureInPicture = {
    get_window: function (self, s) {
        if (s.win && s.win.closed) s.win = null;
        return s.win || null;
    },
    requestWindow: function (self, a, s) {
        var o = a[0] === undefined || a[0] === null ? {} : a[0];
        if (typeof o !== 'object') return Promise.reject(TE("Failed to execute 'requestWindow' on 'DocumentPictureInPicture': The provided value is not of type 'DocumentPictureInPictureOptions'."));
        var w = o.width === undefined ? 0 : Math.trunc(Number(o.width)) || 0, h = o.height === undefined ? 0 : Math.trunc(Number(o.height)) || 0;
        if (global.top !== global) return Promise.reject(DE('NotAllowedError', "Failed to execute 'requestWindow' on 'DocumentPictureInPicture': Opening a PiP window is only allowed from a top-level browsing context."));
        if (global.__cyberIsPiP) return Promise.reject(DE('NotAllowedError', "Failed to execute 'requestWindow' on 'DocumentPictureInPicture': Opening a PiP window from a PiP window is not allowed."));
        if ((w > 0) !== (h > 0)) return Promise.reject(new RangeError("Failed to execute 'requestWindow' on 'DocumentPictureInPicture': If specified, both the width and height must be specified."));
        if (!(typeof global.__cyberTransientActivation === 'function' && global.__cyberTransientActivation()))
            return Promise.reject(DE('NotAllowedError', "Failed to execute 'requestWindow' on 'DocumentPictureInPicture': Document PiP requires user activation"));
        if (s.win && !s.win.closed) { try { s.win.close(); } catch (e) { } }
        var feat = 'popup' + (w > 0 ? ',width=' + w + ',height=' + h : '');
        var pw = null;
        try { pw = global.open('about:blank', '', feat); } catch (e) { pw = null; }
        if (!pw) return Promise.reject(DE('NotAllowedError', "Failed to execute 'requestWindow' on 'DocumentPictureInPicture': The PiP window could not be opened."));
        try { Object.defineProperty(pw, '__cyberIsPiP', { value: true, configurable: true }); } catch (e) { }
        /* (its document's mode the opener's, Document PiP 2.1) */
        try { if (global.document.compatMode === 'BackCompat' && pw.document && pw.document.__cyberQuirks !== undefined) pw.document.__cyberQuirks = true; } catch (e) { }
        s.win = pw;
        /* (the promise first, the enter event in a task after it) */
        global.setTimeout(function () {
            var E = global.DocumentPictureInPictureEvent, ev;
            try { ev = E ? new E('enter', { window: pw }) : new global.Event('enter'); } catch (e) { return; }
            try { if (typeof global.__cyberDispatchTrusted === 'function') global.__cyberDispatchTrusted(self, ev); else self.dispatchEvent(ev); } catch (e) { }
        }, 0);
        return Promise.resolve(pw);
    }
};
impl.HID = {
    getDevices: function () { return Promise.resolve([]); },
    requestDevice: function (self, a) {
        if (a[0] === null || typeof a[0] !== 'object') return Promise.reject(TE("Failed to execute 'requestDevice' on 'HID': The provided value is not of type 'HIDDeviceRequestOptions'."));
        if (!(typeof global.__cyberTransientActivation === 'function' && global.__cyberTransientActivation())) return Promise.reject(DE('SecurityError', "Failed to execute 'requestDevice' on 'HID': Must be handling a user gesture to show a permission request."));
        return Promise.resolve([]);
    }
};
/* ---- Web Bluetooth, against the WebDriver BiDi Bluetooth emulation (testdriver-vendor.js drives __cyberBtSim): a
 * simulated adapter, preconnected peripherals and their GATT services, characteristics and descriptors; each GATT
 * operation is an event for the test to answer, as the BiDi "bluetooth.*" events and simulate*Response commands go ---- */
var BT_SVC = { generic_access: 0x1800, generic_attribute: 0x1801, immediate_alert: 0x1802, link_loss: 0x1803, tx_power: 0x1804,
    current_time: 0x1805, reference_time_update: 0x1806, next_dst_change: 0x1807, glucose: 0x1808, health_thermometer: 0x1809,
    device_information: 0x180a, heart_rate: 0x180d, phone_alert_status: 0x180e, battery_service: 0x180f, blood_pressure: 0x1810,
    alert_notification: 0x1811, human_interface_device: 0x1812, scan_parameters: 0x1813, running_speed_and_cadence: 0x1814,
    automation_io: 0x1815, cycling_speed_and_cadence: 0x1816, cycling_power: 0x1818, location_and_navigation: 0x1819,
    environmental_sensing: 0x181a, body_composition: 0x181b, user_data: 0x181c, weight_scale: 0x181d, bond_management: 0x181e,
    continuous_glucose_monitoring: 0x181f, internet_protocol_support: 0x1820, indoor_positioning: 0x1821, pulse_oximeter: 0x1822,
    http_proxy: 0x1823, transport_discovery: 0x1824, object_transfer: 0x1825, fitness_machine: 0x1826, mesh_provisioning: 0x1827,
    mesh_proxy: 0x1828, reconnection_configuration: 0x1829, insulin_delivery: 0x183a, binary_sensor: 0x183b,
    emergency_configuration: 0x183c, physical_activity_monitor: 0x183e, audio_input_control: 0x1843, volume_control: 0x1844,
    volume_offset_control: 0x1845, coordinated_set_identification: 0x1846, device_time: 0x1847, media_control: 0x1848,
    generic_media_control: 0x1849, constant_tone_extension: 0x184a, telephone_bearer: 0x184b, generic_telephone_bearer: 0x184c,
    microphone_control: 0x184d };
var BT_CHR = { 'gap.device_name': 0x2a00, 'gap.appearance': 0x2a01, 'gap.peripheral_privacy_flag': 0x2a02,
    'gap.reconnection_address': 0x2a03, 'gap.peripheral_preferred_connection_parameters': 0x2a04, 'gatt.service_changed': 0x2a05,
    alert_level: 0x2a06, tx_power_level: 0x2a07, date_time: 0x2a08, day_of_week: 0x2a09, day_date_time: 0x2a0a, exact_time_256: 0x2a0c,
    dst_offset: 0x2a0d, time_zone: 0x2a0e, local_time_information: 0x2a0f, time_with_dst: 0x2a11, time_accuracy: 0x2a12,
    time_source: 0x2a13, reference_time_information: 0x2a14, time_update_control_point: 0x2a16, time_update_state: 0x2a17,
    glucose_measurement: 0x2a18, battery_level: 0x2a19, temperature_measurement: 0x2a1c, temperature_type: 0x2a1d,
    intermediate_temperature: 0x2a1e, measurement_interval: 0x2a21, boot_keyboard_input_report: 0x2a22, system_id: 0x2a23,
    model_number_string: 0x2a24, serial_number_string: 0x2a25, firmware_revision_string: 0x2a26, hardware_revision_string: 0x2a27,
    software_revision_string: 0x2a28, manufacturer_name_string: 0x2a29, 'ieee_11073-20601_regulatory_certification_data_list': 0x2a2a,
    current_time: 0x2a2b, magnetic_declination: 0x2a2c, scan_refresh: 0x2a31, boot_keyboard_output_report: 0x2a32,
    boot_mouse_input_report: 0x2a33, glucose_measurement_context: 0x2a34, blood_pressure_measurement: 0x2a35,
    intermediate_cuff_pressure: 0x2a36, heart_rate_measurement: 0x2a37, body_sensor_location: 0x2a38, heart_rate_control_point: 0x2a39,
    alert_status: 0x2a3f, ringer_control_point: 0x2a40, ringer_setting: 0x2a41, alert_category_id_bit_mask: 0x2a42,
    alert_category_id: 0x2a43, alert_notification_control_point: 0x2a44, unread_alert_status: 0x2a45, new_alert: 0x2a46,
    supported_new_alert_category: 0x2a47, supported_unread_alert_category: 0x2a48, blood_pressure_feature: 0x2a49,
    hid_information: 0x2a4a, report_map: 0x2a4b, hid_control_point: 0x2a4c, report: 0x2a4d, protocol_mode: 0x2a4e,
    scan_interval_window: 0x2a4f, pnp_id: 0x2a50, glucose_feature: 0x2a51, record_access_control_point: 0x2a52,
    rsc_measurement: 0x2a53, rsc_feature: 0x2a54, sc_control_point: 0x2a55, csc_measurement: 0x2a5b, csc_feature: 0x2a5c,
    sensor_location: 0x2a5d, plx_spot_check_measurement: 0x2a5e, plx_continuous_measurement: 0x2a5f, plx_features: 0x2a60,
    cycling_power_measurement: 0x2a63, cycling_power_vector: 0x2a64, cycling_power_feature: 0x2a65, cycling_power_control_point: 0x2a66,
    location_and_speed: 0x2a67, navigation: 0x2a68, position_quality: 0x2a69, ln_feature: 0x2a6a, ln_control_point: 0x2a6b,
    elevation: 0x2a6c, pressure: 0x2a6d, temperature: 0x2a6e, humidity: 0x2a6f, true_wind_speed: 0x2a70, true_wind_direction: 0x2a71,
    apparent_wind_speed: 0x2a72, apparent_wind_direction: 0x2a73, gust_factor: 0x2a74, pollen_concentration: 0x2a75, uv_index: 0x2a76,
    irradiance: 0x2a77, rainfall: 0x2a78, wind_chill: 0x2a79, heat_index: 0x2a7a, dew_point: 0x2a7b, descriptor_value_changed: 0x2a7d,
    aerobic_heart_rate_lower_limit: 0x2a7e, aerobic_threshold: 0x2a7f, age: 0x2a80, anaerobic_heart_rate_lower_limit: 0x2a81,
    anaerobic_heart_rate_upper_limit: 0x2a82, anaerobic_threshold: 0x2a83, aerobic_heart_rate_upper_limit: 0x2a84,
    date_of_birth: 0x2a85, date_of_threshold_assessment: 0x2a86, email_address: 0x2a87, fat_burn_heart_rate_lower_limit: 0x2a88,
    fat_burn_heart_rate_upper_limit: 0x2a89, first_name: 0x2a8a, five_zone_heart_rate_limits: 0x2a8b, gender: 0x2a8c,
    heart_rate_max: 0x2a8d, height: 0x2a8e, hip_circumference: 0x2a8f, last_name: 0x2a90, maximum_recommended_heart_rate: 0x2a91,
    resting_heart_rate: 0x2a92, sport_type_for_aerobic_and_anaerobic_thresholds: 0x2a93, three_zone_heart_rate_limits: 0x2a94,
    two_zone_heart_rate_limit: 0x2a95, vo2_max: 0x2a96, waist_circumference: 0x2a97, weight: 0x2a98, database_change_increment: 0x2a99,
    user_index: 0x2a9a, body_composition_feature: 0x2a9b, body_composition_measurement: 0x2a9c, weight_measurement: 0x2a9d,
    weight_scale_feature: 0x2a9e, user_control_point: 0x2a9f, 'magnetic_flux_density_-_2D': 0x2aa0, 'magnetic_flux_density_-_3D': 0x2aa1,
    language: 0x2aa2, barometric_pressure_trend: 0x2aa3, bond_management_control_point: 0x2aa4, bond_management_feature: 0x2aa5,
    'gap.central_address_resolution_support': 0x2aa6, cgm_measurement: 0x2aa7, cgm_feature: 0x2aa8, cgm_status: 0x2aa9,
    cgm_session_start_time: 0x2aaa, cgm_session_run_time: 0x2aab, cgm_specific_ops_control_point: 0x2aac };
var BT_DSC = { 'gatt.characteristic_extended_properties': 0x2900, 'gatt.characteristic_user_description': 0x2901,
    'gatt.client_characteristic_configuration': 0x2902, 'gatt.server_characteristic_configuration': 0x2903,
    'gatt.characteristic_presentation_format': 0x2904, 'gatt.characteristic_aggregate_format': 0x2905, valid_range: 0x2906,
    external_report_reference: 0x2907, report_reference: 0x2908, number_of_digitals: 0x2909, value_trigger_setting: 0x290a,
    es_configuration: 0x290b, es_measurement: 0x290c, es_trigger_setting: 0x290d, time_trigger_setting: 0x290e };
var BT_KIND = {
    service: { names: BT_SVC, label: 'Service', list: 'services', eg: 'alert_notification' },
    characteristic: { names: BT_CHR, label: 'Characteristic', list: 'characteristics', eg: 'aerobic_heart_rate_lower_limit' },
    descriptor: { names: BT_DSC, label: 'Descriptor', list: 'descriptors', eg: 'gatt.characteristic_presentation_format' } };
function btCanon(n) { return ('0000000' + (n >>> 0).toString(16)).slice(-8) + '-0000-1000-8000-00805f9b34fb'; }
function btResolve(kind, name, fn, iface) {
    if (typeof name === 'number') return btCanon(name);
    var k = BT_KIND[kind];
    name = String(name);
    if (/^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/.test(name)) return name;
    if (Object.prototype.hasOwnProperty.call(k.names, name)) return btCanon(k.names[name]);
    throw TE("Failed to execute '" + fn + "' on '" + iface + "': Invalid " + k.label + " name: '" + name + "'. It must be a valid UUID alias (e.g. 0x1234), " +
             "UUID (lowercase hex characters e.g. '00001234-0000-1000-8000-00805f9b34fb'), or recognized standard name from " +
             'https://www.bluetooth.com/specifications/gatt/' + k.list + " e.g. '" + k.eg + "'.");
}
/* (the GATT blocklist, Web Bluetooth's and the tests' entries) */
var BT_BLOCK = { '00001812-0000-1000-8000-00805f9b34fb': 'exclude', '00001530-1212-efde-1523-785feabcd123': 'exclude',
    'f000ffc0-0451-4000-b000-000000000000': 'exclude', '00060000-0000-1000-8000-00805f9b34fb': 'exclude',
    '0000fffd-0000-1000-8000-00805f9b34fb': 'exclude', '0000fff9-0000-1000-8000-00805f9b34fb': 'exclude',
    '0000fde2-0000-1000-8000-00805f9b34fb': 'exclude',
    '00002a02-0000-1000-8000-00805f9b34fb': 'exclude-writes', '00002a03-0000-1000-8000-00805f9b34fb': 'exclude',
    '00002a25-0000-1000-8000-00805f9b34fb': 'exclude', '00002902-0000-1000-8000-00805f9b34fb': 'exclude-writes',
    '00002903-0000-1000-8000-00805f9b34fb': 'exclude-writes',
    '611c954a-263b-4f4a-aab6-01ddb953f985': 'exclude-reads', 'bad1c9a2-9a5b-4015-8b60-1579bbbf2135': 'exclude-reads',
    'bad2ddcf-60db-45cd-bef9-fd72b153cf7c': 'exclude', 'bad3ec61-3cc3-4954-9702-7977df514114': 'exclude-reads' };
function btBlocked(u) { return BT_BLOCK[u] || ''; }
var BT = { adapter: null, periph: {}, ls: { prompt: [], gatt: [], chr: [], dsc: [] }, prompts: {}, nextPrompt: 1, nextId: 1,
           pend: {}, devices: {}, granted: {}, servers: [] };
function btEmit(kind, ev) {
    global.setTimeout(function () { BT.ls[kind].slice().forEach(function (cb) { try { cb(ev); } catch (e) { } }); }, 0);
}
function btOn(kind, cb) {
    BT.ls[kind].push(cb);
    return function () { var i = BT.ls[kind].indexOf(cb); if (i >= 0) BT.ls[kind].splice(i, 1); };
}
function btFire(target, type, bubbles) {
    var ev;
    try { ev = new global.Event(type, { bubbles: !!bubbles }); } catch (e) { return; }
    try { if (typeof global.__cyberDispatchTrusted === 'function') global.__cyberDispatchTrusted(target, ev); else target.dispatchEvent(ev); } catch (e) { }
}
function btLater(f) { return new Promise(function (res, rej) { global.setTimeout(function () { try { res(f()); } catch (e) { rej(e); } }, 0); }); }
function btBytes(v, what) {
    if (v instanceof ArrayBuffer) return new Uint8Array(v.slice(0));
    if (ArrayBuffer.isView(v)) return new Uint8Array(v.buffer.slice(v.byteOffset, v.byteOffset + v.byteLength));
    throw TE("Failed to execute '" + what + "': The provided value is not of type '(ArrayBuffer or ArrayBufferView)'.");
}
function btDataView(data) {
    var a = Array.isArray(data) ? data : data && typeof data === 'object' && typeof data.length === 'number' ? Array.from(data) : [];
    return new DataView(new Uint8Array(a).buffer);
}
/* (the device object, one per realm and address) */
function btDevice(addr) {
    if (BT.devices[addr]) return BT.devices[addr];
    var p = BT.periph[addr];
    var id = btoa(addr + ':' + (BT.nextId++)).replace(/=+$/, '');
    var d = R.create('BluetoothDevice', { addr: addr, id: id, name: p && p.name !== undefined ? p.name : null, server: null });
    BT.devices[addr] = d;
    return d;
}
function btServer(dev) {
    var ds = R.slots(dev);
    if (!ds.server) {
        ds.server = R.create('BluetoothRemoteGATTServer', { device: dev, addr: ds.addr, connected: false, gen: 0, svc: {} });
        BT.servers.push(ds.server);
    }
    return ds.server;
}
function btDisconnect(server, fire) {
    var s = R.slots(server);
    if (!s.connected) return;
    s.connected = false;
    s.gen++;
    s.svc = {};
    if (fire) btFire(s.device, 'gattserverdisconnected', true);
}
var BT_DISC = function (what) { return DE('NetworkError', 'GATT Server is disconnected. Cannot ' + what + '. (Re)connect first with `device.gatt.connect`.'); };
/* (a filter's devices, Web Bluetooth "matches a filter") */
function btMatches(p, f) {
    if (f.name !== undefined && p.name !== f.name) return false;
    if (f.namePrefix !== undefined && (typeof p.name !== 'string' || p.name.indexOf(f.namePrefix) !== 0)) return false;
    if (f.services && !f.services.every(function (u) { return p.known.indexOf(u) >= 0; })) return false;
    if (f.manufacturerData && !f.manufacturerData.every(function (m) {
        var md = p.mfr.filter(function (x) { return x.key === m.companyIdentifier; })[0];
        if (!md) return false;
        var bytes = md.bytes, pre = m.dataPrefix || [], mask = m.mask;
        if (pre.length > bytes.length) return false;
        for (var i = 0; i < pre.length; i++) { var k = mask ? mask[i] : 0xff; if ((bytes[i] & k) !== (pre[i] & k)) return false; }
        return true;
    })) return false;
    return true;
}
function btFilter(f, what) {
    var pre = "Failed to execute '" + what + "' on 'Bluetooth': ";
    if (f === null || typeof f !== 'object') throw TE(pre + "The provided value is not of type 'BluetoothLEScanFilterInit'.");
    var out = {};
    var any = false;
    if (f.services !== undefined) {
        var sv = Array.from(f.services);
        if (!sv.length) throw TE(pre + "'services', if present, must contain at least one service.");
        out.services = sv.map(function (u) { return btResolve('service', u, what, 'Bluetooth'); });
        any = true;
    }
    if (f.name !== undefined) {
        out.name = String(f.name);
        if (new global.TextEncoder().encode(out.name).length > 248) throw TE(pre + "A device name can't be longer than 248 bytes.");
        any = true;
    }
    if (f.namePrefix !== undefined) {
        out.namePrefix = String(f.namePrefix);
        if (!out.namePrefix.length) throw TE(pre + "'namePrefix', if present, must be non-empty.");
        if (new global.TextEncoder().encode(out.namePrefix).length > 248) throw TE(pre + "A device name can't be longer than 248 bytes.");
        any = true;
    }
    if (f.manufacturerData !== undefined) {
        var md = Array.from(f.manufacturerData);
        if (!md.length) throw TE(pre + "'manufacturerData', if present, must be non-empty to filter devices.");
        var seen = {};
        out.manufacturerData = md.map(function (m) {
            var ci = Number(m === null || typeof m !== 'object' ? undefined : m.companyIdentifier);
            if (!isFinite(ci) || Math.trunc(ci) < 0 || Math.trunc(ci) > 65535) throw TE(pre + "Value is outside the 'unsigned short' value range.");
            ci = Math.trunc(ci);
            if (seen[ci]) throw TE(pre + "Company identifier '" + ci + "' already exists.");
            seen[ci] = true;
            var r = { companyIdentifier: ci };
            if (m.dataPrefix !== undefined) {
                r.dataPrefix = Array.from(btBytes(m.dataPrefix, what));
                if (!r.dataPrefix.length) throw TE(pre + "'dataPrefix', if present, must be non-empty.");
            }
            if (m.mask !== undefined) {
                r.mask = Array.from(btBytes(m.mask, what));
                if (!r.dataPrefix || r.mask.length !== r.dataPrefix.length) throw TE(pre + "'dataPrefix' and 'mask' must have the same length.");
            }
            return r;
        });
        any = true;
    }
    if (f.serviceData !== undefined) any = true;
    if (!any) throw TE(pre + 'A filter must restrict the devices in some way.');
    return out;
}
function btGattError(code) {
    if (code === 2 || code === 3 || code === 6) return DE('NotSupportedError', 'GATT operation not permitted.');
    if (code === 5 || code === 8 || code === 15) return DE('SecurityError', 'GATT operation not authorized.');
    return DE('NotSupportedError', 'GATT Error Unknown.');
}
global.__cyberBtSim = Object.freeze({
    on: btOn,
    adapter: function (p) { BT.adapter = p && p.state ? String(p.state) : 'powered-on'; },
    disable: function () {
        BT.adapter = null; BT.periph = {}; BT.prompts = {}; BT.pend = {};
        BT.servers.forEach(function (sv) { btDisconnect(sv, false); });
        BT.servers = []; BT.devices = {}; BT.granted = {};
    },
    peripheral: function (p) {
        var a = String(p.address), old = BT.periph[a];
        var mfr = (p.manufacturerData || []).map(function (m) {
            var raw = typeof m.data === 'string' ? atob(m.data) : '';
            var b = []; for (var i = 0; i < raw.length; i++) b.push(raw.charCodeAt(i) & 0xff);
            return { key: Number(m.key), bytes: b };
        });
        BT.periph[a] = { address: a, name: p.name, mfr: mfr, known: (p.knownServiceUuids || []).map(String), services: old ? old.services : [] };
    },
    gattResponse: function (p) {
        var k = 'gatt|' + p.address, f = BT.pend[k];
        if (f) { delete BT.pend[k]; f(Number(p.code) | 0); }
    },
    gattDisconnect: function (p) {
        var per = BT.periph[String(p.address)];
        if (per) per.linked = false;
        BT.servers.forEach(function (sv) { if (R.slots(sv).addr === String(p.address)) btDisconnect(sv, true); });
    },
    service: function (p) {
        var per = BT.periph[String(p.address)];
        if (!per) throw new Error('no such peripheral');
        if (p.type === 'remove') {
            for (var i = 0; i < per.services.length; i++) if (per.services[i].uuid === p.uuid) { per.services.splice(i, 1); break; }
        } else per.services.push({ id: BT.nextId++, uuid: String(p.uuid), chars: [] });
    },
    characteristic: function (p) {
        var per = BT.periph[String(p.address)], sv = per && per.services.filter(function (x) { return x.uuid === p.serviceUuid; })[0];
        if (!sv) throw new Error('no such service');
        if (p.type === 'remove') {
            for (var i = 0; i < sv.chars.length; i++) if (sv.chars[i].uuid === p.characteristicUuid) { sv.chars.splice(i, 1); break; }
        } else {
            var pr = p.characteristicProperties || {};
            var has = function (n, m) { return !!(pr[n] || (m && pr[m])); };
            sv.chars.push({ id: BT.nextId++, uuid: String(p.characteristicUuid), descs: [],
                props: { broadcast: has('broadcast'), read: has('read'), writeWithoutResponse: has('writeWithoutResponse', 'write-without-response'),
                         write: has('write'), notify: has('notify'), indicate: has('indicate'),
                         authenticatedSignedWrites: has('authenticatedSignedWrites', 'authenticated-signed-writes'),
                         reliableWrite: has('reliableWrite', 'reliable-write'), writableAuxiliaries: has('writableAuxiliaries', 'writable-auxiliaries') } });
        }
    },
    descriptor: function (p) {
        var per = BT.periph[String(p.address)], sv = per && per.services.filter(function (x) { return x.uuid === p.serviceUuid; })[0];
        var ch = sv && sv.chars.filter(function (x) { return x.uuid === p.characteristicUuid; })[0];
        if (!ch) throw new Error('no such characteristic');
        if (p.type === 'remove') {
            for (var i = 0; i < ch.descs.length; i++) if (ch.descs[i].uuid === p.descriptorUuid) { ch.descs.splice(i, 1); break; }
        } else ch.descs.push({ id: BT.nextId++, uuid: String(p.descriptorUuid) });
    },
    response: function (kind, p) {
        var k = kind + '|' + p.address + '|' + p.serviceUuid + '|' + p.characteristicUuid + (kind === 'dsc' ? '|' + p.descriptorUuid : '');
        var f = BT.pend[k];
        if (f) { delete BT.pend[k]; f(Number(p.code) | 0, p.data); }
    },
    prompt: function (p) {
        var pr = BT.prompts[String(p.prompt)];
        if (!pr) throw new Error('no such prompt');
        delete BT.prompts[String(p.prompt)];
        if (p.accept === false) { pr.reject(DE('NotFoundError', 'User cancelled the requestDevice() chooser.')); return; }
        var a = String(p.device);
        if (!BT.periph[a]) { pr.reject(DE('NotFoundError', 'User cancelled the requestDevice() chooser.')); return; }
        var g = BT.granted[a] || (BT.granted[a] = []);
        pr.services.forEach(function (u) { if (g.indexOf(u) < 0) g.push(u); });
        pr.resolve(btDevice(a));
    }
});
/* (a document whose origin, or its top-level one, is opaque: no Bluetooth, Web Bluetooth 4) */
function btOpaque() { try { if (global.origin === 'null') return true; return global.top.origin === 'null'; } catch (e) { return false; } }
impl.BluetoothUUID = {
    static_getService: function (a) { return btResolve('service', a[0], 'getService', 'BluetoothUUID'); },
    static_getCharacteristic: function (a) { return btResolve('characteristic', a[0], 'getCharacteristic', 'BluetoothUUID'); },
    static_getDescriptor: function (a) { return btResolve('descriptor', a[0], 'getDescriptor', 'BluetoothUUID'); },
    static_canonicalUUID: function (a) {
        var n = Number(a[0]);
        if (!isFinite(n) || Math.trunc(n) < 0 || Math.trunc(n) > 4294967295) throw TE("Failed to execute 'canonicalUUID' on 'BluetoothUUID': Value is outside the 'unsigned long' value range.");
        return btCanon(Math.trunc(n));
    }
};
impl.Bluetooth = {
    getAvailability: function () { return Promise.resolve(BT.adapter === 'powered-on' || BT.adapter === 'powered-off'); },
    getDevices: function () {
        if (btOpaque()) return Promise.reject(DE('SecurityError', "Failed to execute 'getDevices' on 'Bluetooth': Access to the feature \"bluetooth\" is disallowed by permissions policy."));
        return Promise.resolve(Object.keys(BT.granted).filter(function (a) { return BT.periph[a]; }).map(btDevice)); },
    requestDevice: function (self, a) {
        var what = 'requestDevice', pre = "Failed to execute 'requestDevice' on 'Bluetooth': ";
        if (btOpaque()) return Promise.reject(DE('SecurityError', pre + 'Access to the feature "bluetooth" is disallowed for opaque origins.'));
        var o = a[0] === undefined || a[0] === null ? {} : a[0];
        var filters, excl, optional = [];
        try {
            if (typeof o !== 'object') throw TE(pre + "The provided value is not of type 'RequestDeviceOptions'.");
            var accept = !!o.acceptAllDevices;
            if (o.exclusionFilters !== undefined && o.filters === undefined) throw TE(pre + "'filters' member must be present if 'exclusionFilters' is present.");
            if ((o.filters !== undefined) === accept) throw TE(pre + "Either 'filters' should be present or 'acceptAllDevices' should be true, but not both.");
            if (o.filters !== undefined) {
                filters = Array.from(o.filters);
                if (!filters.length) throw TE(pre + "'filters' member must be non-empty to find any devices.");
                filters = filters.map(function (f) { return btFilter(f, what); });
            }
            if (o.exclusionFilters !== undefined) {
                excl = Array.from(o.exclusionFilters);
                if (!excl.length) throw TE(pre + "'exclusionFilters' member must be non-empty to exclude any device.");
                excl = excl.map(function (f) { return btFilter(f, what); });
            }
            if (o.optionalServices !== undefined) optional = Array.from(o.optionalServices).map(function (u) { return btResolve('service', u, what, 'Bluetooth'); });
            if (filters && filters.some(function (f) { return (f.services || []).some(function (u) { return btBlocked(u) === 'exclude'; }); }))
                throw DE('SecurityError', 'requestDevice() called with a filter containing a blocklisted UUID or manufacturer data. https://goo.gl/4NeimX');
        } catch (e) { return Promise.reject(e); }
        if (global.top !== global && global.location.origin !== global.top.location.origin) { }
        if (!(typeof global.__cyberTransientActivation === 'function' && global.__cyberTransientActivation()))
            return Promise.reject(DE('SecurityError', pre + 'Must be handling a user gesture to show a permission request.'));
        if (BT.adapter !== 'powered-on') return Promise.reject(DE('NotFoundError', 'Bluetooth adapter not available.'));
        var services = [];
        (filters || []).forEach(function (f) { (f.services || []).forEach(function (u) { if (services.indexOf(u) < 0) services.push(u); }); });
        optional.forEach(function (u) { if (btBlocked(u) !== 'exclude' && services.indexOf(u) < 0) services.push(u); });
        var devices = Object.keys(BT.periph).map(function (k) { return BT.periph[k]; }).filter(function (p) {
            if (filters && !filters.some(function (f) { return btMatches(p, f); })) return false;
            if (excl && excl.some(function (f) { return btMatches(p, f); })) return false;
            return true;
        }).map(function (p) { return { id: p.address, name: p.name === undefined ? null : p.name }; });
        var id = String(BT.nextPrompt++);
        return new Promise(function (resolve, reject) {
            BT.prompts[id] = { resolve: resolve, reject: reject, services: services };
            btEmit('prompt', { context: 'cyber', prompt: id, devices: devices });
        });
    },
    requestLEScan: function () { return Promise.reject(DE('NotSupportedError', 'Bluetooth scanning is not available.')); }
};
impl.BluetoothDevice = {
    get_gatt: function (self, s) { return btServer(self); },
    forget: function (self, a, s) {
        delete BT.granted[s.addr];
        if (s.server) btDisconnect(s.server, false);
        delete BT.devices[s.addr];
        return Promise.resolve();
    },
    watchAdvertisements: function () { return Promise.reject(DE('NotSupportedError', 'watchAdvertisements() is not supported.')); }
};
impl.BluetoothRemoteGATTServer = {
    connect: function (self, a, s) {
        if (!BT.granted[s.addr]) return Promise.reject(DE('SecurityError', "Failed to execute 'connect' on 'BluetoothRemoteGATTServer': The device has been forgotten."));
        if (s.connected) return Promise.resolve(self);
        var per = BT.periph[s.addr];
        /* (a peripheral the system holds a link to still: connected again at once, no new attempt for the test to answer) */
        if (per && per.linked) return btLater(function () { if (!s.connected) { s.connected = true; s.gen++; s.svc = {}; } return self; });
        return new Promise(function (resolve, reject) {
            BT.pend['gatt|' + s.addr] = function (code) {
                if (code !== 0) { reject(DE('NetworkError', 'Connection attempt failed.')); return; }
                if (per) per.linked = true;
                if (!s.connected) { s.connected = true; s.gen++; s.svc = {}; }
                resolve(self);
            };
            btEmit('gatt', { context: 'cyber', address: s.addr });
        });
    },
    disconnect: function (self, a, s) { btDisconnect(self, true); },
    getPrimaryService: function (self, a, s) { return btServices(self, s, a[0], true, 'getPrimaryService'); },
    getPrimaryServices: function (self, a, s) { return btServices(self, s, a[0], false, 'getPrimaryServices'); }
};
function btServices(self, s, uuid, single, fn) {
    if (uuid !== undefined) {
        try { uuid = btResolve('service', uuid, fn, 'BluetoothRemoteGATTServer'); } catch (e) { return Promise.reject(e); }
        if (btBlocked(uuid) === 'exclude') return Promise.reject(DE('SecurityError', 'getPrimaryService(s) called with blocklisted UUID. https://goo.gl/4NeimX'));
    }
    if (!s.connected) return Promise.reject(BT_DISC('retrieve services'));
    var g = BT.granted[s.addr] || [];
    if (uuid !== undefined && g.indexOf(uuid) < 0)
        return Promise.reject(DE('SecurityError', "Origin is not allowed to access the service. Tip: Add the service UUID to 'optionalServices' in requestDevice() options. https://goo.gl/HxfxSQ"));
    if (uuid === undefined && !g.length)
        return Promise.reject(DE('SecurityError', "Origin is not allowed to access any service. Tip: Add the service UUID to 'optionalServices' in requestDevice() options. https://goo.gl/HxfxSQ"));
    var gen = s.gen;
    return btLater(function () {
        if (!s.connected || s.gen !== gen) throw BT_DISC('retrieve services');
        var per = BT.periph[s.addr];
        var list = (per ? per.services : []).filter(function (sv) {
            if (btBlocked(sv.uuid) === 'exclude') return false;
            return uuid === undefined ? g.indexOf(sv.uuid) >= 0 : sv.uuid === uuid;
        });
        if (!list.length) throw DE('NotFoundError', uuid !== undefined ? 'No Services matching UUID ' + uuid + ' found in Device.' : 'No Services found in device.');
        var objs = list.map(function (sv) {
            return s.svc[sv.id] || (s.svc[sv.id] = R.create('BluetoothRemoteGATTService',
                { uuid: sv.uuid, isPrimary: true, device: s.device, server: self, rec: sv, gen: gen, chr: {} }));
        });
        return single ? objs[0] : objs;
    });
}
function btSvcAlive(ss) { var per = BT.periph[R.slots(ss.server).addr]; return !!per && per.services.indexOf(ss.rec) >= 0; }
impl.BluetoothRemoteGATTService = {
    getCharacteristic: function (self, a, s) { return btChars(self, s, a[0], true, 'getCharacteristic'); },
    getCharacteristics: function (self, a, s) { return btChars(self, s, a[0], false, 'getCharacteristics'); },
    getIncludedService: function () { return Promise.reject(DE('NotFoundError', 'No Services found in service.')); },
    getIncludedServices: function () { return Promise.reject(DE('NotFoundError', 'No Services found in service.')); }
};
function btChars(self, s, uuid, single, fn) {
    if (uuid !== undefined) {
        try { uuid = btResolve('characteristic', uuid, fn, 'BluetoothRemoteGATTService'); } catch (e) { return Promise.reject(e); }
        if (btBlocked(uuid) === 'exclude') return Promise.reject(DE('SecurityError', 'getCharacteristic(s) called with blocklisted UUID. https://goo.gl/4NeimX'));
    }
    var sv = R.slots(s.server);
    var check = function () {
        if (!sv.connected) throw BT_DISC('retrieve characteristics');
        if (sv.gen !== s.gen) throw DE('InvalidStateError', 'Service with UUID ' + s.uuid + ' is no longer valid. Remember to retrieve the service again after reconnecting.');
        if (!btSvcAlive(s)) throw DE('InvalidStateError', 'GATT Service no longer exists.');
    };
    try { check(); } catch (e) { return Promise.reject(e); }
    return btLater(function () {
        check();
        var list = s.rec.chars.filter(function (c) { return btBlocked(c.uuid) !== 'exclude' && (uuid === undefined || c.uuid === uuid); });
        if (!list.length) throw DE('NotFoundError', uuid !== undefined ? 'No Characteristics matching UUID ' + uuid + ' found in Service with UUID ' + s.uuid + '.' : 'No Characteristics found in service.');
        var objs = list.map(function (c) {
            return s.chr[c.id] || (s.chr[c.id] = R.create('BluetoothRemoteGATTCharacteristic', { service: self, uuid: c.uuid, rec: c, svc: s, value: null,
                properties: R.create('BluetoothCharacteristicProperties', Object.assign({}, c.props)), dsc: {} }));
        });
        return single ? objs[0] : objs;
    });
}
/* (an operation's state checks: the server, then the service, the characteristic, the descriptor still there) */
function btChrCheck(s, what) {
    var svs = s.svc, sv = R.slots(svs.server);
    if (!sv.connected) throw BT_DISC(what);
    if (sv.gen !== svs.gen) throw DE('InvalidStateError', 'Characteristic with UUID ' + s.uuid + ' is no longer valid. Remember to retrieve the characteristic again after reconnecting.');
    if (!btSvcAlive(svs)) throw DE('InvalidStateError', 'GATT Service no longer exists.');
    if (svs.rec.chars.indexOf(s.rec) < 0) throw DE('InvalidStateError', 'GATT Characteristic no longer exists.');
}
function btKey(kind, cs, ds) {
    var svs = cs.svc;
    return kind + '|' + R.slots(svs.server).addr + '|' + svs.uuid + '|' + cs.uuid + (ds ? '|' + ds.uuid : '');
}
function btOp(kind, cs, ds, type, data, wait) {
    var svs = cs.svc, addr = R.slots(svs.server).addr;
    var ev = { context: 'cyber', address: addr, serviceUuid: svs.uuid, characteristicUuid: cs.uuid, type: type };
    if (ds) ev.descriptorUuid = ds.uuid;
    if (data) ev.data = data;
    if (!wait) { btEmit(kind, ev); return Promise.resolve({ code: 0 }); }
    return new Promise(function (resolve) {
        BT.pend[btKey(kind, cs, ds)] = function (code, d) { resolve({ code: code, data: d }); };
        btEmit(kind, ev);
    });
}
function btWrite(self, a, s, mode, fn) {
    var bytes;
    try {
        if (a.length < 1) throw TE("Failed to execute '" + fn + "' on 'BluetoothRemoteGATTCharacteristic': 1 argument required, but only 0 present.");
        bytes = btBytes(a[0], fn + "' on 'BluetoothRemoteGATTCharacteristic");
        btChrCheck(s, 'perform GATT operations');
        if (btBlocked(s.uuid) === 'exclude-writes') throw DE('SecurityError', 'writeValue() called on blocklisted object marked exclude-writes. https://goo.gl/4NeimX');
        if (bytes.length > 512) throw DE('InvalidModificationError', "Value can't exceed 512 bytes.");
        var p = s.rec.props;
        var ok = mode === 'with' ? p.write : mode === 'without' ? p.writeWithoutResponse : (p.write || p.writeWithoutResponse);
        if (!ok) throw DE('NotSupportedError', 'GATT operation not permitted.');
    } catch (e) { return Promise.reject(e); }
    var withResp = mode === 'with' || (mode === 'any' && s.rec.props.write);
    var gen = R.slots(s.svc.server).gen;
    return btOp('chr', s, null, withResp ? 'write-with-response' : 'write-without-response', Array.from(bytes), withResp).then(function (r) {
        var sv = R.slots(s.svc.server);
        if (!sv.connected || sv.gen !== gen) throw BT_DISC('perform GATT operations');
        if (r.code !== 0) throw btGattError(r.code);
        s.value = new DataView(bytes.buffer);
    });
}
impl.BluetoothRemoteGATTCharacteristic = {
    getDescriptor: function (self, a, s) { return btDescs(self, s, a[0], true, 'getDescriptor'); },
    getDescriptors: function (self, a, s) { return btDescs(self, s, a[0], false, 'getDescriptors'); },
    readValue: function (self, a, s) {
        try {
            btChrCheck(s, 'perform GATT operations');
            if (btBlocked(s.uuid) === 'exclude-reads') throw DE('SecurityError', 'readValue() called on blocklisted object marked exclude-reads. https://goo.gl/4NeimX');
            if (!s.rec.props.read) throw DE('NotSupportedError', 'GATT operation not permitted.');
        } catch (e) { return Promise.reject(e); }
        var gen = R.slots(s.svc.server).gen;
        return btOp('chr', s, null, 'read', null, true).then(function (r) {
            var sv = R.slots(s.svc.server);
            if (!sv.connected || sv.gen !== gen) throw BT_DISC('perform GATT operations');
            if (r.code !== 0) throw btGattError(r.code);
            var dv = btDataView(r.data);
            s.value = dv;
            btFire(self, 'characteristicvaluechanged', true);
            return dv;
        });
    },
    writeValue: function (self, a, s) { return btWrite(self, a, s, 'any', 'writeValue'); },
    writeValueWithResponse: function (self, a, s) { return btWrite(self, a, s, 'with', 'writeValueWithResponse'); },
    writeValueWithoutResponse: function (self, a, s) { return btWrite(self, a, s, 'without', 'writeValueWithoutResponse'); },
    startNotifications: function (self, a, s) {
        try {
            btChrCheck(s, 'perform GATT operations');
            if (!s.rec.props.notify && !s.rec.props.indicate) throw DE('NotSupportedError', 'GATT operation not permitted.');
        } catch (e) { return Promise.reject(e); }
        return btLater(function () { btChrCheck(s, 'perform GATT operations'); return self; });
    },
    stopNotifications: function (self, a, s) {
        try { btChrCheck(s, 'perform GATT operations'); } catch (e) { return Promise.reject(e); }
        return btLater(function () { return self; });
    }
};
function btDescs(self, s, uuid, single, fn) {
    if (uuid !== undefined) {
        try { uuid = btResolve('descriptor', uuid, fn, 'BluetoothRemoteGATTCharacteristic'); } catch (e) { return Promise.reject(e); }
        if (btBlocked(uuid) === 'exclude') return Promise.reject(DE('SecurityError', 'getDescriptor(s) called with blocklisted UUID. https://goo.gl/4NeimX'));
    }
    try { btChrCheck(s, 'retrieve descriptors'); } catch (e) { return Promise.reject(e); }
    return btLater(function () {
        btChrCheck(s, 'retrieve descriptors');
        var list = s.rec.descs.filter(function (d) { return btBlocked(d.uuid) !== 'exclude' && (uuid === undefined || d.uuid === uuid); });
        if (!list.length) throw DE('NotFoundError', uuid !== undefined ? 'No Descriptors matching UUID ' + uuid + ' found in Characteristic with UUID ' + s.uuid + '.' : 'No Descriptors found in Characteristic with UUID ' + s.uuid + '.');
        var objs = list.map(function (d) {
            return s.dsc[d.id] || (s.dsc[d.id] = R.create('BluetoothRemoteGATTDescriptor', { characteristic: self, uuid: d.uuid, rec: d, chs: s, value: null }));
        });
        return single ? objs[0] : objs;
    });
}
function btDscCheck(s) {
    btChrCheck(s.chs, 'perform GATT operations');
    if (s.chs.rec.descs.indexOf(s.rec) < 0) throw DE('InvalidStateError', 'GATT Descriptor no longer exists.');
}
impl.BluetoothRemoteGATTDescriptor = {
    readValue: function (self, a, s) {
        try {
            btDscCheck(s);
            if (btBlocked(s.uuid) === 'exclude-reads') throw DE('SecurityError', 'readValue() called on blocklisted object marked exclude-reads. https://goo.gl/4NeimX');
        } catch (e) { return Promise.reject(e); }
        var gen = R.slots(s.chs.svc.server).gen;
        return btOp('dsc', s.chs, s, 'read', null, true).then(function (r) {
            var sv = R.slots(s.chs.svc.server);
            if (!sv.connected || sv.gen !== gen) throw BT_DISC('perform GATT operations');
            if (r.code !== 0) throw btGattError(r.code);
            s.value = btDataView(r.data);
            return s.value;
        });
    },
    writeValue: function (self, a, s) {
        var bytes;
        try {
            if (a.length < 1) throw TE("Failed to execute 'writeValue' on 'BluetoothRemoteGATTDescriptor': 1 argument required, but only 0 present.");
            bytes = btBytes(a[0], "writeValue' on 'BluetoothRemoteGATTDescriptor");
            btDscCheck(s);
            if (btBlocked(s.uuid) === 'exclude-writes') throw DE('SecurityError', 'writeValue() called on blocklisted object marked exclude-writes. https://goo.gl/4NeimX');
            if (bytes.length > 512) throw DE('InvalidModificationError', "Value can't exceed 512 bytes.");
        } catch (e) { return Promise.reject(e); }
        var gen = R.slots(s.chs.svc.server).gen;
        return btOp('dsc', s.chs, s, 'write-with-response', Array.from(bytes), true).then(function (r) {
            var sv = R.slots(s.chs.svc.server);
            if (!sv.connected || sv.gen !== gen) throw BT_DISC('perform GATT operations');
            if (r.code !== 0) throw btGattError(r.code);
            s.value = new DataView(bytes.buffer);
        });
    }
};
impl.USBConnectionEvent = { construct: function (self, a, s) {
    if (!(s.device instanceof global.USBDevice)) throw TE("Failed to construct 'USBConnectionEvent': Failed to read the 'device' property from 'USBConnectionEventInit': Failed to convert value to 'USBDevice'.");
} };
impl.USBInTransferResult = { construct: function (self, a, s) { s.status = usbStatus(a[0], 'USBInTransferResult'); s.data = usbView(a[1], 'USBInTransferResult'); } };
impl.USBOutTransferResult = { construct: function (self, a, s) { s.status = usbStatus(a[0], 'USBOutTransferResult'); s.bytesWritten = a[1] === undefined ? 0 : a[1] >>> 0; } };
impl.USBIsochronousInTransferPacket = { construct: function (self, a, s) { s.status = usbStatus(a[0], 'USBIsochronousInTransferPacket'); s.data = usbView(a[1], 'USBIsochronousInTransferPacket'); } };
impl.USBIsochronousOutTransferPacket = { construct: function (self, a, s) { s.status = usbStatus(a[0], 'USBIsochronousOutTransferPacket'); s.bytesWritten = a[1] === undefined ? 0 : a[1] >>> 0; } };
function usbPackets(v, C, what) {
    if (v === null || typeof v !== 'object' || typeof v[Symbol.iterator] !== 'function') throw TE("Failed to construct '" + what + "': The provided value cannot be converted to a sequence.");
    var arr = Array.from(v);
    arr.forEach(function (p) { if (!(p instanceof global[C])) throw TE("Failed to construct '" + what + "': Failed to convert value to '" + C + "'."); });
    return Object.freeze(arr);
}
impl.USBIsochronousInTransferResult = { construct: function (self, a, s) { s.packets = usbPackets(a[0], 'USBIsochronousInTransferPacket', 'USBIsochronousInTransferResult'); s.data = usbView(a[1], 'USBIsochronousInTransferResult'); } };
impl.USBIsochronousOutTransferResult = { construct: function (self, a, s) { s.packets = usbPackets(a[0], 'USBIsochronousOutTransferPacket', 'USBIsochronousOutTransferResult'); } };

/* (the descriptor objects: made once per device, the constructors find them) */
function usbDevSlots(d) { var s = R.slots(d); if (!s || !s.rec) throw TE('Illegal invocation'); return s; }
function usbMakeDescriptors(dev, rec) {
    return Object.freeze(rec.init.configurations.map(function (c) {
        var cs = { device: dev, info: c, configurationValue: c.configurationValue, configurationName: c.configurationName === undefined ? null : String(c.configurationName) };
        var co = R.create('USBConfiguration', cs);
        cs.interfaces = Object.freeze((c.interfaces || []).map(function (i) {
            var is = { device: dev, config: co, info: i, interfaceNumber: i.interfaceNumber };
            var io = R.create('USBInterface', is);
            is.alternates = Object.freeze((i.alternates || []).map(function (al) {
                var as = { device: dev, iface: io, info: al, alternateSetting: al.alternateSetting, interfaceClass: al.interfaceClass, interfaceSubclass: al.interfaceSubclass,
                           interfaceProtocol: al.interfaceProtocol, interfaceName: al.interfaceName === undefined ? null : String(al.interfaceName) };
                var ao = R.create('USBAlternateInterface', as);
                as.endpoints = Object.freeze((al.endpoints || []).map(function (e) {
                    return R.create('USBEndpoint', { alt: ao, endpointNumber: e.endpointNumber, direction: e.direction, type: e.type, packetSize: e.packetSize });
                }));
                return ao;
            }));
            return io;
        }));
        return co;
    }));
}
function usbFrom(o, C, what, n) {
    var s = o instanceof global[C] ? R.slots(o) : null;
    if (!s) throw TE("Failed to construct '" + what + "': parameter " + n + " is not of type '" + C + "'.");
    return s;
}
impl.USBConfiguration = { construct: function (self, a, s) {
    var ds = usbFrom(a[0], 'USBDevice', 'USBConfiguration', 1), v = a[1] & 0xff;
    var c = ds.configurations.filter(function (x) { return R.slots(x).configurationValue === v; })[0];
    if (!c) throw new RangeError("Failed to construct 'USBConfiguration': Invalid configuration value.");
    Object.assign(s, R.slots(c));
} };
impl.USBInterface = {
    construct: function (self, a, s) {
        var cs = usbFrom(a[0], 'USBConfiguration', 'USBInterface', 1), n = a[1] & 0xff;
        var i = cs.interfaces.filter(function (x) { return R.slots(x).interfaceNumber === n; })[0];
        if (!i) throw new RangeError("Failed to construct 'USBInterface': Invalid interface index.");
        Object.assign(s, R.slots(i));
    },
    get_claimed: function (self, s) {
        var ds = R.slots(s.device);
        return !!(ds.cur && ds.cur.configurationValue === R.slots(s.config).configurationValue && ds.claimed[s.interfaceNumber]);
    },
    get_alternate: function (self, s) {
        var ds = R.slots(s.device), want = 0;
        if (ds.cur && ds.cur.configurationValue === R.slots(s.config).configurationValue && ds.claimed[s.interfaceNumber]) want = ds.alt[s.interfaceNumber] || 0;
        return s.alternates.filter(function (x) { return R.slots(x).alternateSetting === want; })[0] || null;
    }
};
impl.USBAlternateInterface = { construct: function (self, a, s) {
    var is = usbFrom(a[0], 'USBInterface', 'USBAlternateInterface', 1), n = a[1] & 0xff;
    var al = is.alternates.filter(function (x) { return R.slots(x).alternateSetting === n; })[0];
    if (!al) throw new RangeError("Failed to construct 'USBAlternateInterface': Invalid alternate setting.");
    Object.assign(s, R.slots(al));
} };
impl.USBEndpoint = { construct: function (self, a, s) {
    var as = usbFrom(a[0], 'USBAlternateInterface', 'USBEndpoint', 1), n = a[1] & 0xff, dir = String(a[2]);
    if (dir !== 'in' && dir !== 'out') throw TE("Failed to construct 'USBEndpoint': The provided value '" + dir + "' is not a valid enum value of type USBDirection.");
    var e = as.endpoints.filter(function (x) { var es = R.slots(x); return es.endpointNumber === n && es.direction === dir; })[0];
    if (!e) throw new RangeError("Failed to construct 'USBEndpoint': No such endpoint exists in the given alternate interface.");
    Object.assign(s, R.slots(e));
} };

/* USBDevice: Blink's state checks, in its order; each operation completes from a task, as a device's answer comes */
var usbLater = function (f) { global.setTimeout(f, 0); };
function usbCheck(s, need) {
    if (!s.rec.connected) return DE('NotFoundError', 'The device was disconnected.');
    if (need.noChange) {
        if (s.busy) return DE('InvalidStateError', 'An operation that changes the device state is in progress.');
        if (need.noIfaceChange && Object.keys(s.ibusy).some(function (k) { return s.ibusy[k]; })) return DE('InvalidStateError', 'An operation that changes interface state is in progress.');
    }
    if (need.opened && !s.opened) return DE('InvalidStateError', 'The device must be opened first.');
    if (need.configured && !s.cur) return DE('InvalidStateError', 'The device must have a configuration selected.');
    return null;
}
function usbIface(s, n) { return (s.cur && s.cur.interfaces || []).filter(function (i) { return i.interfaceNumber === n; })[0] || null; }
function usbEndpointOk(s, dir, n) {
    if (n === 0 || n >= 16) return DE('IndexSizeError', 'The specified endpoint number is out of range.');
    var ok = Object.keys(s.claimed).some(function (k) {
        if (!s.claimed[k]) return false;
        var i = usbIface(s, +k), al = i && (i.alternates || []).filter(function (x) { return x.alternateSetting === (s.alt[k] || 0); })[0];
        return al && (al.endpoints || []).some(function (e) { return e.endpointNumber === n && e.direction === dir; });
    });
    return ok ? null : DE('NotFoundError', 'The specified endpoint is not part of a claimed and selected alternate interface.');
}
function usbOp(check, run) {
    return new Promise(function (res, rej) {
        if (check) { rej(check); return; }
        var r = run();
        if (r && typeof r.then === 'function') r.then(res, rej); else res(r);
    });
}
function usbAfter(s, f) {
    return new Promise(function (res, rej) {
        usbLater(function () {
            if (!s.rec.connected) { rej(DE('NotFoundError', 'The device was disconnected.')); return; }
            try { res(f()); } catch (e) { rej(e); }
        });
    });
}
function usbSetup(setup, what) {
    if (setup === null || typeof setup !== 'object') throw TE("Failed to execute '" + what + "' on 'USBDevice': The provided value is not of type 'USBControlTransferParameters'.");
    var out = {};
    [['requestType', ['standard', 'class', 'vendor'], 'USBRequestType'], ['recipient', ['device', 'interface', 'endpoint', 'other'], 'USBRecipient']].forEach(function (m) {
        if (setup[m[0]] === undefined) throw TE("Failed to execute '" + what + "' on 'USBDevice': required member " + m[0] + ' is undefined.');
        var v = String(setup[m[0]]);
        if (m[1].indexOf(v) < 0) throw TE("Failed to execute '" + what + "' on 'USBDevice': The provided value '" + v + "' is not a valid enum value of type " + m[2] + '.');
        out[m[0]] = v;
    });
    ['request', 'value', 'index'].forEach(function (k) {
        if (setup[k] === undefined) throw TE("Failed to execute '" + what + "' on 'USBDevice': required member " + k + ' is undefined.');
    });
    out.request = setup.request & 0xff;
    out.value = setup.value & 0xffff;
    out.index = setup.index & 0xffff;
    return out;
}
function usbControlCheck(s, p) {
    var e = usbCheck(s, { noChange: true, noIfaceChange: false, opened: true });
    if (e) return e;
    if (p.recipient === 'interface') {
        if (!s.cur) return DE('InvalidStateError', 'The device must have a configuration selected.');
        var n = p.index & 0xff;
        if (!usbIface(s, n)) return DE('NotFoundError', 'The interface number provided is not supported by the device in its current configuration.');
        if (s.ibusy[n]) return DE('InvalidStateError', 'An operation that changes interface state is in progress.');
        if (!s.claimed[n]) return DE('InvalidStateError', 'The specified interface has not been claimed.');
    } else if (p.recipient === 'endpoint') {
        if (!s.cur) return DE('InvalidStateError', 'The device must have a configuration selected.');
        var ep = p.index & 0x0f, dir = p.index & 0x80 ? 'in' : 'out';
        var x = usbEndpointOk(s, dir, ep);
        if (x) return x.name === 'IndexSizeError' ? DE('NotFoundError', x.message) : x;
    }
    return null;
}
function usbEpCheck(s, dir, n) {
    var e = usbCheck(s, { opened: true, configured: true });
    return e || usbEndpointOk(s, dir, n & 0xff);
}
impl.USBDevice = {
    get_configuration: function (self, s) {
        if (!s.cur) return null;
        var v = s.cur.configurationValue;
        return s.configurations.filter(function (c) { return R.slots(c).configurationValue === v; })[0] || null;
    },
    get_opened: function (self, s) { return !!s.opened && s.rec.connected; },
    open: function (self, a, s) {
        return usbOp(usbCheck(s, { noChange: true, noIfaceChange: true }), function () {
            if (s.opened) return undefined;
            s.busy = true;
            return usbAfter(s, function () { s.busy = false; s.opened = true; }).catch(function (e) { s.busy = false; throw e; });
        });
    },
    close: function (self, a, s) {
        return usbOp(usbCheck(s, { noChange: true, noIfaceChange: true }), function () {
            if (!s.opened) return undefined;
            s.busy = true;
            return usbAfter(s, function () { s.busy = false; s.opened = false; s.claimed = {}; s.alt = {}; }).catch(function (e) { s.busy = false; throw e; });
        });
    },
    forget: function (self, a, s) { return Promise.resolve(undefined); },
    selectConfiguration: function (self, a, s) {
        var v = a[0] & 0xff;
        return usbOp(usbCheck(s, { noChange: true, noIfaceChange: true, opened: true }), function () {
            var c = s.rec.init.configurations.filter(function (x) { return x.configurationValue === v; })[0];
            if (!c) throw DE('NotFoundError', 'The configuration value provided is not supported by the device.');
            if (s.cur === c) return undefined;
            s.busy = true;
            return usbAfter(s, function () { s.busy = false; s.cur = c; s.claimed = {}; s.alt = {}; }).catch(function (e) { s.busy = false; throw e; });
        });
    },
    claimInterface: function (self, a, s) {
        var n = a[0] & 0xff;
        return usbOp(usbCheck(s, { noChange: true, opened: true, configured: true }), function () {
            var i = usbIface(s, n);
            if (!i) throw DE('NotFoundError', 'The interface number provided is not supported by the device in its current configuration.');
            if (s.ibusy[n]) throw DE('InvalidStateError', 'An operation that changes interface state is in progress.');
            if (s.claimed[n]) return undefined;
            s.ibusy[n] = true;
            return usbAfter(s, function () {
                s.ibusy[n] = false;
                if ((i.alternates || []).some(function (al) { return USB_PROTECTED.indexOf(al.interfaceClass) >= 0; }))
                    throw DE('SecurityError', 'The requested interface implements a protected class.');
                s.claimed[n] = true;
                s.alt[n] = 0;
            }).catch(function (e) { s.ibusy[n] = false; throw e; });
        });
    },
    releaseInterface: function (self, a, s) {
        var n = a[0] & 0xff;
        return usbOp(usbCheck(s, { noChange: true, opened: true, configured: true }), function () {
            if (!usbIface(s, n)) throw DE('NotFoundError', 'The interface number provided is not supported by the device in its current configuration.');
            if (s.ibusy[n]) throw DE('InvalidStateError', 'An operation that changes interface state is in progress.');
            if (!s.claimed[n]) return undefined;
            s.ibusy[n] = true;
            return usbAfter(s, function () { s.ibusy[n] = false; s.claimed[n] = false; s.alt[n] = 0; }).catch(function (e) { s.ibusy[n] = false; throw e; });
        });
    },
    selectAlternateInterface: function (self, a, s) {
        var n = a[0] & 0xff, v = a[1] & 0xff;
        return usbOp(usbCheck(s, { noChange: true, opened: true, configured: true }), function () {
            var i = usbIface(s, n);
            if (!i) throw DE('NotFoundError', 'The interface number provided is not supported by the device in its current configuration.');
            if (s.ibusy[n]) throw DE('InvalidStateError', 'An operation that changes interface state is in progress.');
            if (!s.claimed[n]) throw DE('InvalidStateError', 'The specified interface has not been claimed.');
            if (!(i.alternates || []).some(function (x) { return x.alternateSetting === v; })) throw DE('NotFoundError', 'The alternate setting provided is not supported by the device in its current configuration.');
            s.ibusy[n] = true;
            return usbAfter(s, function () { s.ibusy[n] = false; s.alt[n] = v; }).catch(function (e) { s.ibusy[n] = false; throw e; });
        });
    },
    controlTransferIn: function (self, a, s) {
        var p = usbSetup(a[0], 'controlTransferIn'), len = a[1] & 0xffff;
        return usbOp(usbControlCheck(s, p), function () {
            return usbAfter(s, function () {
                var b = new Uint8Array([len >> 8, len & 0xff, p.request, p.value >> 8, p.value & 0xff, p.index >> 8, p.index & 0xff]);
                return new global.USBInTransferResult('ok', new global.DataView(b.buffer));
            });
        });
    },
    controlTransferOut: function (self, a, s) {
        var p = usbSetup(a[0], 'controlTransferOut'), n = usbBytesLen(a[1]);
        return usbOp(usbControlCheck(s, p) || (n > USB_LIMIT ? DE('DataError', 'The data buffer exceeded its maximum size.') : null), function () {
            return usbAfter(s, function () { return new global.USBOutTransferResult('ok', n); });
        });
    },
    clearHalt: function (self, a, s) {
        var dir = String(a[0]);
        if (dir !== 'in' && dir !== 'out') throw TE("Failed to execute 'clearHalt' on 'USBDevice': The provided value '" + dir + "' is not a valid enum value of type USBDirection.");
        return usbOp(usbEpCheck(s, dir, a[1]), function () { return usbAfter(s, function () { return undefined; }); });
    },
    transferIn: function (self, a, s) {
        var len = a[1] >>> 0;
        return usbOp(usbEpCheck(s, 'in', a[0]) || (len > USB_LIMIT ? DE('DataError', 'The data buffer exceeded its maximum size.') : null), function () {
            return usbAfter(s, function () {
                var b = new Uint8Array(len);
                for (var i = 0; i < len; i++) b[i] = i & 0xff;
                return new global.USBInTransferResult('ok', new global.DataView(b.buffer));
            });
        });
    },
    transferOut: function (self, a, s) {
        var n = usbBytesLen(a[1]);
        return usbOp(usbEpCheck(s, 'out', a[0]) || (n > USB_LIMIT ? DE('DataError', 'The data buffer exceeded its maximum size.') : null), function () {
            return usbAfter(s, function () { return new global.USBOutTransferResult('ok', n); });
        });
    },
    isochronousTransferIn: function (self, a, s) {
        var lens = Array.from(a[1], function (x) { return x >>> 0; });
        var tot = lens.reduce(function (x, y) { return x + y; }, 0);
        return usbOp(usbEpCheck(s, 'in', a[0]) || (tot > USB_LIMIT ? DE('DataError', 'The total packet length exceeded the maximum size.') : null), function () {
            return usbAfter(s, function () {
                var b = new Uint8Array(tot), off = 0, packets = [];
                lens.forEach(function (l) {
                    for (var j = 0; j < l; j++) b[off + j] = j & 0xff;
                    packets.push(new global.USBIsochronousInTransferPacket('ok', new global.DataView(b.buffer, off, l)));
                    off += l;
                });
                return new global.USBIsochronousInTransferResult(packets, new global.DataView(b.buffer));
            });
        });
    },
    isochronousTransferOut: function (self, a, s) {
        var n = usbBytesLen(a[1]);
        var lens = Array.from(a[2], function (x) { return x >>> 0; });
        var tot = lens.reduce(function (x, y) { return x + y; }, 0);
        var bad = tot > USB_LIMIT ? DE('DataError', 'The total packet length exceeded the maximum size.') :
                  tot !== n ? DE('DataError', 'The data buffer size must match the sum of packetLengths.') : null;
        return usbOp(usbEpCheck(s, 'out', a[0]) || bad, function () {
            return usbAfter(s, function () {
                return new global.USBIsochronousOutTransferResult(lens.map(function (l) { return new global.USBIsochronousOutTransferPacket('ok', l); }));
            });
        });
    },
    reset: function (self, a, s) {
        return usbOp(usbCheck(s, { noChange: true, noIfaceChange: true, opened: true }), function () {
            s.busy = true;
            return usbAfter(s, function () { s.busy = false; }).catch(function (e) { s.busy = false; throw e; });
        });
    }
};
function usbPolicyError() {
    if (typeof global.__cyberPermissionsPolicyAllows === 'function' && !global.__cyberPermissionsPolicyAllows('usb'))
        return DE('SecurityError', 'Access to the feature "usb" is disallowed by permissions policy.');
    return null;
}
function usbFilters(list, what) {
    if (list === undefined) return [];
    if (list === null || typeof list !== 'object' || typeof list[Symbol.iterator] !== 'function') throw TE("Failed to execute 'requestDevice' on 'USB': The provided value cannot be converted to a sequence.");
    return Array.from(list, function (f) {
        f = f || {};
        var o = {};
        ['vendorId', 'productId', 'classCode', 'subclassCode', 'protocolCode'].forEach(function (k) {
            if (f[k] !== undefined) o[k] = k === 'vendorId' || k === 'productId' ? f[k] & 0xffff : f[k] & 0xff;
        });
        if (f.serialNumber !== undefined) o.serialNumber = String(f.serialNumber);
        if ('productId' in o && !('vendorId' in o)) throw TE("Failed to execute 'requestDevice' on 'USB': A filter containing a productId must also contain a vendorId.");
        if ('subclassCode' in o && !('classCode' in o)) throw TE("Failed to execute 'requestDevice' on 'USB': A filter containing a subclassCode must also contain a classCode.");
        if ('protocolCode' in o && !('subclassCode' in o)) throw TE("Failed to execute 'requestDevice' on 'USB': A filter containing a protocolCode must also contain a subclassCode.");
        return o;
    });
}
impl.USB = {
    getDevices: function (self, a, s) {
        var pe = usbPolicyError();
        if (pe) return Promise.reject(pe);
        return new Promise(function (res) {
            usbLater(function () { res(usbState.devices.filter(function (r) { return r.connected; }).map(function (r) { return r.obj; })); });
        });
    },
    requestDevice: function (self, a, s) {
        var pe = usbPolicyError();
        if (pe) return Promise.reject(pe);
        var o = a[0];
        if (o === null || typeof o !== 'object') return Promise.reject(TE("Failed to execute 'requestDevice' on 'USB': The provided value is not of type 'USBDeviceRequestOptions'."));
        if (o.filters === undefined && arguments.length) { /* (filters is required) */ }
        if (!(typeof global.__cyberTransientActivation === 'function' && global.__cyberTransientActivation()))
            return Promise.reject(DE('SecurityError', "Failed to execute 'requestDevice' on 'USB': Must be handling a user gesture to show a permission request."));
        var filters, excl;
        try {
            if (o.filters === undefined) throw TE("Failed to execute 'requestDevice' on 'USB': required member filters is undefined.");
            filters = usbFilters(o.filters);
            excl = usbFilters(o.exclusionFilters);
        } catch (e) { return Promise.reject(e); }
        return new Promise(function (res, rej) {
            var none = function () { rej(DE('NotFoundError', 'No device selected.')); };
            var t = usbState.test;
            if (!t || typeof t.onrequestdevice !== 'function') { usbLater(none); return; }
            var ev = {
                filters: filters, exclusionFilters: excl,
                respondWith: function (v) {
                    Promise.resolve(v).then(function (fake) {
                        var r = usbState.devices.filter(function (x) { return x.fake === fake && x.connected; })[0];
                        if (r) res(r.obj); else none();
                    }, none);
                }
            };
            try { t.onrequestdevice(ev); } catch (e) { none(); }
        });
    }
};
/* ================================================================ WebXR Device API (immersive-web), its core: sessions,
 * reference spaces, frames, views, poses, input sources and the WebGL layer, over the WebXR Test API's fake devices
 * (navigator.xr.test: simulateDeviceConnection and FakeXRDevice, as the Chromium polyfill has them; every origin a
 * transform in the device's "local" space).  Part of idl_apis3 (tools/idl_apis_build.js); impl, R, TE, DE are its. */
var XRM = {
    I: function () { return [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]; },
    mul: function (a, b) {
        var o = new Array(16);
        for (var c = 0; c < 4; c++) for (var r = 0; r < 4; r++) {
            var s = 0;
            for (var k = 0; k < 4; k++) s += a[k * 4 + r] * b[c * 4 + k];
            o[c * 4 + r] = s;
        }
        return o;
    },
    /* (a rigid transform's matrix: position, unit quaternion; column-major) */
    fromPQ: function (p, q) {
        var x = q[0], y = q[1], z = q[2], w = q[3];
        return [1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w), 0,
                2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w), 0,
                2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y), 0,
                p[0], p[1], p[2], 1];
    },
    toPQ: function (m) {
        var t = m[0] + m[5] + m[10], q;
        if (t > 0) { var s = Math.sqrt(t + 1) * 2; q = [(m[6] - m[9]) / s, (m[8] - m[2]) / s, (m[1] - m[4]) / s, 0.25 * s]; }
        else if (m[0] > m[5] && m[0] > m[10]) { var s1 = Math.sqrt(1 + m[0] - m[5] - m[10]) * 2; q = [0.25 * s1, (m[4] + m[1]) / s1, (m[8] + m[2]) / s1, (m[6] - m[9]) / s1]; }
        else if (m[5] > m[10]) { var s2 = Math.sqrt(1 + m[5] - m[0] - m[10]) * 2; q = [(m[4] + m[1]) / s2, 0.25 * s2, (m[9] + m[6]) / s2, (m[8] - m[2]) / s2]; }
        else { var s3 = Math.sqrt(1 + m[10] - m[0] - m[5]) * 2; q = [(m[8] + m[2]) / s3, (m[9] + m[6]) / s3, 0.25 * s3, (m[1] - m[4]) / s3]; }
        var n = Math.hypot(q[0], q[1], q[2], q[3]) || 1;
        return { p: [m[12], m[13], m[14]], q: [q[0] / n, q[1] / n, q[2] / n, q[3] / n] };
    },
    inv: function (m) {
        /* (rigid: the rotation's transpose, the translation turned back) */
        var r = [m[0], m[4], m[8], 0, m[1], m[5], m[9], 0, m[2], m[6], m[10], 0, 0, 0, 0, 1];
        r[12] = -(r[0] * m[12] + r[4] * m[13] + r[8] * m[14]);
        r[13] = -(r[1] * m[12] + r[5] * m[13] + r[9] * m[14]);
        r[14] = -(r[2] * m[12] + r[6] * m[13] + r[10] * m[14]);
        return r;
    },
    point: function (m, x, y, z) { return [m[0] * x + m[4] * y + m[8] * z + m[12], m[1] * x + m[5] * y + m[9] * z + m[13], m[2] * x + m[6] * y + m[10] * z + m[14]]; },
    fromInit: function (t) {
        if (!t) return XRM.I();
        var p = t.position || [0, 0, 0], q = t.orientation || [0, 0, 0, 1];
        var n = Math.hypot(q[0], q[1], q[2], q[3]) || 1;
        return XRM.fromPQ([+p[0] || 0, +p[1] || 0, +p[2] || 0], [q[0] / n, q[1] / n, q[2] / n, q[3] / n]);
    },
    /* (a projection from a field of view, degrees, and the near and far planes) */
    fromFov: function (f, near, far) {
        var u = Math.tan(f.upDegrees * Math.PI / 180), d = Math.tan(-f.downDegrees * Math.PI / 180);
        var l = Math.tan(-f.leftDegrees * Math.PI / 180), rr = Math.tan(f.rightDegrees * Math.PI / 180);
        var xs = 2 / (l + rr), ys = 2 / (u + d), nf = 1 / (near - far);
        return [xs, 0, 0, 0, 0, ys, 0, 0, -((l - rr) * xs * 0.5), (u - d) * ys * 0.5, (near + far) * nf, -1, 0, 0, 2 * far * near * nf, 0];
    },
    perspective: function (fovy, aspect, near, far) {
        var f = 1 / Math.tan(fovy / 2), nf = 1 / (near - far);
        return [f / aspect, 0, 0, 0, 0, f, 0, 0, 0, 0, (far + near) * nf, -1, 0, 0, 2 * far * near * nf, 0];
    }
};
var xrActivate = function (f) {
    if (typeof global.__cyberActivate === 'function') global.__cyberActivate();
    try { return f(); } finally { }
};
var XRS = { devices: [], immersive: null, sessions: [], system: null };
var xrSlots = function (o, C) { var s = o && R.slots(o); if (!s || (C && !(o instanceof global[C]))) throw TE('Illegal invocation'); return s; };
var DPRO = function (x, y, z, w) { return global.DOMPointReadOnly ? new global.DOMPointReadOnly(x, y, z, w) : { x: x, y: y, z: z, w: w }; };

/* ---- XRRigidTransform ---- */
function xrRT(m) {
    var pq = XRM.toPQ(m);
    return R.create('XRRigidTransform', { p: pq.p, q: pq.q, m: m.slice() });
}
impl.XRRigidTransform = {
    construct: function (self, a, s) {
        var pi = a[0], oi = a[1];
        var rd = function (d, def, what) {
            if (d === undefined || d === null) return def.slice();
            if (typeof d !== 'object') throw TE("Failed to construct 'XRRigidTransform': The provided value is not of type 'DOMPointInit'.");
            return [d.x === undefined ? def[0] : Number(d.x), d.y === undefined ? def[1] : Number(d.y), d.z === undefined ? def[2] : Number(d.z), d.w === undefined ? def[3] : Number(d.w)];
        };
        var p = rd(pi, [0, 0, 0, 1]), q = rd(oi, [0, 0, 0, 1]);
        if (!p.concat(q).every(isFinite)) throw TE("Failed to construct 'XRRigidTransform': The provided value is non-finite.");
        if (p[3] !== 1) throw TE("Failed to construct 'XRRigidTransform': W component of position must be 1.0.");
        var n = Math.hypot(q[0], q[1], q[2], q[3]);
        if (!n) throw DE('InvalidStateError', "Failed to construct 'XRRigidTransform': Orientation's length cannot be 0.");
        s.p = [p[0], p[1], p[2]];
        s.q = [q[0] / n, q[1] / n, q[2] / n, q[3] / n];
        s.m = XRM.fromPQ(s.p, s.q);
    },
    get_position: function (self, s) { return s.posO || (s.posO = DPRO(s.p[0], s.p[1], s.p[2], 1)); },
    get_orientation: function (self, s) { return s.oriO || (s.oriO = DPRO(s.q[0], s.q[1], s.q[2], s.q[3])); },
    get_matrix: function (self, s) { if (!s.matO) s.matO = new Float32Array(s.m); return s.matO; },
    get_inverse: function (self, s) {
        if (!s.invO) { s.invO = xrRT(XRM.inv(s.m)); R.slots(s.invO).invO = self; }
        return s.invO;
    }
};

/* ---- spaces: each its device-space origin (native) and its origin offset ---- */
function xrMojoFrom(space) {
    var s = R.slots(space), sess = R.slots(s.session), dev = sess.dev, nat;
    switch (s.kind) {
    case 'local': case 'unbounded': nat = XRM.I(); break;
    case 'viewer': nat = sess.mode === 'inline' && !sess.sensors ? XRM.I() : dev && dev.viewer ? dev.viewer : null; break;
    case 'local-floor': nat = dev && dev.floor ? dev.floor : XRM.fromPQ([0, -1.6, 0], [0, 0, 0, 1]); break;
    case 'bounded-floor': nat = dev && dev.floor ? dev.floor : null; break;
    case 'target': nat = s.input && s.input.connected ? xrInputTarget(s.input) : null; break;
    case 'grip': nat = s.input && s.input.connected && s.input.grip ? s.input.grip : null; break;
    default: nat = null;
    }
    return nat ? XRM.mul(nat, s.offset) : null;
}
function xrInputTarget(inp) {
    var dev = inp.dev;
    if (inp.mode === 'tracked-pointer') return XRM.mul(inp.grip || XRM.I(), inp.inputFromPointer);
    return dev && dev.viewer ? XRM.mul(dev.viewer, inp.inputFromPointer) : null;
}
var XR_SPACE_TYPES = ['viewer', 'local', 'local-floor', 'bounded-floor', 'unbounded'];
function xrMakeSpace(session, kind, offset) {
    var C = kind === 'bounded-floor' ? 'XRBoundedReferenceSpace' : 'XRReferenceSpace';
    var sp = R.create(C, { session: session, kind: kind, offset: offset || XRM.I() });
    R.slots(session).spaces.push(sp);
    return sp;
}
impl.XRReferenceSpace = {
    getOffsetReferenceSpace: function (self, a, s) {
        var t = a[0];
        if (!(t instanceof global.XRRigidTransform)) throw TE("Failed to execute 'getOffsetReferenceSpace' on 'XRReferenceSpace': parameter 1 is not of type 'XRRigidTransform'.");
        return xrMakeSpace(s.session, s.kind, XRM.mul(s.offset, R.slots(t).m));
    }
};
impl.XRBoundedReferenceSpace = {
    get_boundsGeometry: function (self, s) {
        var dev = R.slots(s.session).dev, b = dev && dev.bounds ? dev.bounds : [];
        var key = JSON.stringify(b) + s.offset.join(',');
        if (s.bgKey === key) return s.bgO;
        var inv = XRM.inv(s.offset);
        s.bgKey = key;
        s.bgO = Object.freeze(b.map(function (pt) { var v = XRM.point(inv, +pt.x || 0, 0, +pt.z || 0); return DPRO(v[0], 0, v[2], 1); }));
        return s.bgO;
    }
};

/* ---- frames, poses, views ---- */
function xrPose(C, m, emulated, extra) {
    var sl = { transform: xrRT(m), emulatedPosition: !!emulated, linearVelocity: null, angularVelocity: null };
    if (extra) Object.assign(sl, extra);
    return R.create(C, sl);
}
function xrCheckFrame(s, what) {
    if (!s.active) throw DE('InvalidStateError', "Failed to execute '" + what + "' on 'XRFrame': XRFrame access outside the callback that produced it is invalid.");
}
impl.XRFrame = {
    get_session: function (self, s) { return s.session; },
    get_predictedDisplayTime: function (self, s) { return s.time; },
    getViewerPose: function (self, a, s) {
        xrCheckFrame(s, 'getViewerPose');
        var ref = a[0];
        if (!(ref instanceof global.XRReferenceSpace)) throw TE("Failed to execute 'getViewerPose' on 'XRFrame': parameter 1 is not of type 'XRReferenceSpace'.");
        if (R.slots(ref).session !== s.session) throw DE('InvalidStateError', "Failed to execute 'getViewerPose' on 'XRFrame': The reference space is from another session.");
        if (!s.animation) throw DE('InvalidStateError', "Failed to execute 'getViewerPose' on 'XRFrame': getViewerPose can only be called on XRFrame objects passed to XRSession.requestAnimationFrame callbacks.");
        var ss = R.slots(s.session), dev = ss.dev;
        var base = xrMojoFrom(ref);
        var viewer = ss.mode === 'inline' && !ss.sensors ? XRM.I() : dev && dev.viewer ? dev.viewer : null;
        if (!base || !viewer) return null;
        var refFromMojo = XRM.inv(base);
        var rs = R.slots(ss.renderState);
        var views = [];
        var list = ss.mode === 'inline' ? [{ eye: 'none', offset: XRM.I(), inline: true }] : (dev ? dev.views.concat(ss.secondary ? dev.secondaryViews : []) : []);
        list.forEach(function (v, i) {
            var pm;
            if (v.inline) {
                var layer = rs.baseLayer, cv = layer && R.slots(layer).gl ? R.slots(layer).gl.canvas : null;
                var aspect = cv && cv.width && cv.height ? cv.width / cv.height : 1;
                pm = XRM.perspective(rs.inlineVerticalFieldOfView || Math.PI / 2, aspect, rs.depthNear, rs.depthFar);
            } else if (v.projectionMatrix) pm = v.projectionMatrix.slice();
            else if (v.fov) pm = XRM.fromFov(v.fov, rs.depthNear, rs.depthFar);
            else pm = XRM.perspective(Math.PI / 2, 1, rs.depthNear, rs.depthFar);
            var key = i;
            var vw = s.views[key];
            if (!vw) {
                vw = R.create('XRView', { eye: v.eye || 'none', index: i, session: s.session, frame: self, def: v, pm: pm,
                    transform: xrRT(XRM.mul(refFromMojo, XRM.mul(viewer, v.offset))), isFirstPersonObserver: !!v.isFirstPersonObserver,
                    recommendedViewportScale: null, requestedScale: null, camera: null });
                s.views[key] = vw;
            }
            views.push(vw);
        });
        return xrPose('XRViewerPose', XRM.mul(refFromMojo, viewer), dev && dev.viewerEmulated, { views: Object.freeze(views) });
    },
    getPose: function (self, a, s) {
        xrCheckFrame(s, 'getPose');
        var sp = a[0], bs = a[1];
        if (!(sp instanceof global.XRSpace) || !(bs instanceof global.XRSpace)) throw TE("Failed to execute 'getPose' on 'XRFrame': parameter is not of type 'XRSpace'.");
        if (R.slots(sp).session !== s.session || R.slots(bs).session !== s.session) throw DE('InvalidStateError', "Failed to execute 'getPose' on 'XRFrame': The space is from another session.");
        var m1 = xrMojoFrom(sp), m0 = xrMojoFrom(bs);
        if (!m1 || !m0) return null;
        var dev = R.slots(s.session).dev, k = R.slots(sp), kb = R.slots(bs);
        var em = (dev && dev.viewerEmulated && (k.kind === 'viewer' || kb.kind === 'viewer')) ||
                 ((k.kind === 'grip' || k.kind === 'target') && k.input && k.input.gripEmulated) ||
                 ((kb.kind === 'grip' || kb.kind === 'target') && kb.input && kb.input.gripEmulated);
        return xrPose('XRPose', XRM.mul(XRM.inv(m0), m1), em);
    }
};
impl.XRView = {
    get_projectionMatrix: function (self, s) { if (!s.pmO) s.pmO = new Float32Array(s.pm); return s.pmO; },
    requestViewportScale: function (self, a, s) {
        var v = a[0];
        if (v === null || v === undefined || isNaN(v) || v <= 0) return;
        s.requestedScale = Math.min(1, Math.max(0.2, Number(v)));
    }
};
impl.XRViewerPose = {};
impl.XRPose = {};

/* ---- the WebGL layer ---- */
impl.XRWebGLLayer = {
    construct: function (self, a, s) {
        var sess = a[0], gl = a[1], o = a[2] === undefined || a[2] === null ? {} : a[2];
        if (!(sess instanceof global.XRSession)) throw TE("Failed to construct 'XRWebGLLayer': parameter 1 is not of type 'XRSession'.");
        var ok = gl && ((global.WebGLRenderingContext && gl instanceof global.WebGLRenderingContext) || (global.WebGL2RenderingContext && gl instanceof global.WebGL2RenderingContext));
        if (!ok) throw TE("Failed to construct 'XRWebGLLayer': parameter 2 is not of type '(WebGLRenderingContext or WebGL2RenderingContext)'.");
        var ss = R.slots(sess);
        if (ss.ended) throw DE('InvalidStateError', "Failed to construct 'XRWebGLLayer': Cannot create an XRWebGLLayer with an XRSession that has ended.");
        if (gl.isContextLost && gl.isContextLost()) throw DE('InvalidStateError', "Failed to construct 'XRWebGLLayer': Cannot create an XRWebGLLayer with a lost WebGL context.");
        var attrs = gl.getContextAttributes ? gl.getContextAttributes() : {};
        if (ss.mode !== 'inline' && !(attrs && attrs.xrCompatible)) throw DE('InvalidStateError', "Failed to construct 'XRWebGLLayer': WebGL context must be marked as XR compatible in order to use with an immersive XRSession.");
        var scale = o.framebufferScaleFactor === undefined ? 1 : Number(o.framebufferScaleFactor);
        if (!(scale > 0)) scale = 1;
        scale = Math.min(Math.max(scale, 0.2), ss.dev && ss.dev.maxScale ? ss.dev.maxScale : 2);
        s.session = sess; s.gl = gl; s.scale = scale;
        s.antialias = o.antialias === undefined ? true : !!o.antialias;
        s.ignoreDepthValues = o.depth === false;
        s.fixedFoveation = ss.mode === 'inline' ? null : 0;
        if (ss.mode === 'inline') { s.framebuffer = null; }
        else {
            s.framebuffer = gl.createFramebuffer ? gl.createFramebuffer() : null;
            if (s.framebuffer) { try { Object.defineProperty(s.framebuffer, '__cyberXROpaque', { value: true }); } catch (e) { } }
        }
    },
    get_framebufferWidth: function (self, s) {
        var ss = R.slots(s.session);
        if (ss.mode === 'inline') return s.gl.drawingBufferWidth;
        var w = 0;
        (ss.dev ? ss.dev.views : []).forEach(function (v) { w += v.res.width; });
        return Math.round(w * s.scale);
    },
    get_framebufferHeight: function (self, s) {
        var ss = R.slots(s.session);
        if (ss.mode === 'inline') return s.gl.drawingBufferHeight;
        var h = 0;
        (ss.dev ? ss.dev.views : []).forEach(function (v) { h = Math.max(h, v.res.height); });
        return Math.round(h * s.scale);
    },
    getViewport: function (self, a, s) {
        var v = a[0];
        if (!(v instanceof global.XRView)) throw TE("Failed to execute 'getViewport' on 'XRWebGLLayer': parameter 1 is not of type 'XRView'.");
        var vs = R.slots(v), ss = R.slots(s.session);
        if (vs.session !== s.session) throw DE('InvalidStateError', "Failed to execute 'getViewport' on 'XRWebGLLayer': The view's session differs from the layer's.");
        var fs = R.slots(vs.frame);
        if (!fs.active || !fs.animation) throw DE('InvalidStateError', "Failed to execute 'getViewport' on 'XRWebGLLayer': The view's frame is not active.");
        if (vs.vpO && vs.vpLayer === self) return vs.vpO;
        var x = 0, y = 0, w, h;
        if (ss.mode === 'inline') { w = s.gl.drawingBufferWidth; h = s.gl.drawingBufferHeight; }
        else {
            var views = ss.dev ? ss.dev.views.concat(ss.secondary ? ss.dev.secondaryViews : []) : [];
            for (var i = 0; i < vs.index; i++) x += views[i] ? views[i].res.width : 0;
            var vr = views[vs.index] ? views[vs.index].res : { width: 0, height: 0 };
            var sc = vs.requestedScale === null ? 1 : vs.requestedScale;
            x = Math.round(x * s.scale); w = Math.round(vr.width * s.scale * sc); h = Math.round(vr.height * s.scale * sc);
        }
        vs.vpO = R.create('XRViewport', { x: x, y: y, width: w, height: h });
        vs.vpLayer = self;
        return vs.vpO;
    },
    static_getNativeFramebufferScaleFactor: function (a) {
        var sess = a[0];
        if (!(sess instanceof global.XRSession)) throw TE("Failed to execute 'getNativeFramebufferScaleFactor' on 'XRWebGLLayer': parameter 1 is not of type 'XRSession'.");
        var ss = R.slots(sess);
        return ss.ended ? 0 : 1;
    }
};
impl.XRViewport = {};
impl.XRRenderState = {};

/* ---- input sources ---- */
function xrInputArray(session) {
    var arr = R.create('XRInputSourceArray', { list: [] });
    return arr;
}
function xrInputArraySet(arr, list) {
    var s = R.slots(arr), old = s.list.length;
    s.list = list.slice();
    for (var i = 0; i < Math.max(old, list.length); i++) {
        if (i < list.length) Object.defineProperty(arr, i, { value: list[i], enumerable: true, configurable: true, writable: false });
        else delete arr[i];
    }
}
impl.XRInputSourceArray = { get_length: function (self, s) { return s.list.length; } };
function xrInputObject(inp, session) {
    var o = R.create('XRInputSource', { handedness: inp.handedness, targetRayMode: inp.mode, profiles: Object.freeze(inp.profiles.slice()),
        gamepad: null, hand: null, skipRendering: false, inp: inp, session: session });
    var sl = R.slots(o);
    sl.targetRaySpace = R.create('XRSpace', { session: session, kind: 'target', offset: XRM.I(), input: inp });
    sl.gripSpace = inp.mode === 'tracked-pointer' && inp.grip ? R.create('XRSpace', { session: session, kind: 'grip', offset: XRM.I(), input: inp }) : null;
    return o;
}
impl.XRInputSource = {};
impl.XRSpace = {};

/* ---- sessions ---- */
var XR_MODES = ['inline', 'immersive-vr', 'immersive-ar'];
var XR_FEATURES = ['viewer', 'local', 'local-floor', 'bounded-floor', 'unbounded', 'hit-test', 'dom-overlay', 'light-estimation', 'anchors',
                   'depth-sensing', 'secondary-views', 'camera-access', 'layers', 'plane-detection', 'hand-tracking', 'mesh-detection', 'body-tracking'];
function xrSchedule(sess) {
    var ss = R.slots(sess);
    if (ss.timer || ss.ended || !ss.rafs.length) return;
    ss.timer = global.setTimeout(function () { ss.timer = 0; xrTick(sess); }, 16);
}
function xrFire(target, ev) {
    try { if (typeof global.__cyberDispatchTrusted === 'function') global.__cyberDispatchTrusted(target, ev); else target.dispatchEvent(ev); } catch (e) { }
}
function xrTick(sess) {
    var ss = R.slots(sess);
    if (ss.ended) return;
    /* (the pending render state, applied at the frame's start) */
    if (ss.pendingRS) {
        var rs = R.slots(ss.renderState), p = ss.pendingRS;
        ss.pendingRS = null;
        ss.renderState = R.create('XRRenderState', Object.assign({}, rs, p));
    }
    var frame = R.create('XRFrame', { session: sess, active: true, animation: false, time: global.performance.now(), views: {} });
    /* (the input source changes and select events since the last frame, in this frame) */
    xrInputUpdates(sess, frame);
    if (ss.ended) return;
    if (ss.visibility === 'hidden') { R.slots(frame).active = false; xrSchedule(sess); return; }
    var blocked = !R.slots(ss.renderState).baseLayer;
    var cbs = blocked ? [] : ss.rafs.splice(0);
    var fs = R.slots(frame);
    fs.animation = true;
    var t = fs.time;
    cbs.forEach(function (c) {
        if (c.cancelled || ss.ended) return;
        try { c.fn.call(sess, t, frame); } catch (e) { if (global.reportError) global.reportError(e); }
    });
    fs.active = false;
    xrSchedule(sess);
}
function xrInputUpdates(sess, frame) {
    var ss = R.slots(sess), dev = ss.dev;
    if (!dev || ss.mode === 'inline') return;
    var cur = R.slots(ss.inputSources).list, want = [];
    dev.inputs.forEach(function (inp) {
        if (!inp.connected) return;
        if (!inp.objs.get(sess) || inp.objs.get(sess).__stale) {
            var o = xrInputObject(inp, sess);
            inp.objs.set(sess, o);
        }
        want.push(inp.objs.get(sess));
    });
    var added = want.filter(function (o) { return cur.indexOf(o) < 0; }), removed = cur.filter(function (o) { return want.indexOf(o) < 0; });
    if (added.length || removed.length) {
        xrInputArraySet(ss.inputSources, want);
        var E = global.XRInputSourcesChangeEvent;
        if (E) xrFire(sess, new E('inputsourceschange', { session: sess, added: added, removed: removed }));
    }
    var fs = R.slots(frame);
    dev.inputs.forEach(function (inp) {
        var o = inp.objs.get(sess);
        if (!o || !inp.events.length) return;
        var evs = inp.events.splice(0);
        var EI = global.XRInputSourceEvent;
        evs.forEach(function (t) {
            if (ss.ended || !EI) return;
            fs.active = true;
            xrFire(sess, new EI(t, { frame: frame, inputSource: o }));
        });
    });
}
impl.XRSession = {
    get_renderState: function (self, s) { return s.renderState; },
    get_inputSources: function (self, s) { return s.inputSources; },
    get_enabledFeatures: function (self, s) { return s.enabledFeaturesO; },
    get_visibilityState: function (self, s) { return s.visibility; },
    get_environmentBlendMode: function (self, s) { return s.mode === 'immersive-ar' ? 'alpha-blend' : 'opaque'; },
    get_interactionMode: function (self, s) { return s.mode === 'immersive-ar' ? 'screen-space' : 'world-space'; },
    get_frameRate: function () { return null; },
    get_supportedFrameRates: function () { return null; },
    get_isSystemKeyboardSupported: function () { return false; },
    updateRenderState: function (self, a, s) {
        if (s.ended) throw DE('InvalidStateError', "Failed to execute 'updateRenderState' on 'XRSession': This XRSession has ended.");
        var o = a[0] === undefined || a[0] === null ? {} : a[0];
        if (typeof o !== 'object') throw TE("Failed to execute 'updateRenderState' on 'XRSession': The provided value is not of type 'XRRenderStateInit'.");
        var p = s.pendingRS || {};
        if (o.baseLayer !== undefined && o.baseLayer !== null) {
            if (!(o.baseLayer instanceof global.XRWebGLLayer)) throw TE("Failed to execute 'updateRenderState' on 'XRSession': baseLayer is not an XRWebGLLayer.");
            if (R.slots(o.baseLayer).session !== self) throw DE('InvalidStateError', "Failed to execute 'updateRenderState' on 'XRSession': Called with a layer created with a different session.");
        }
        if (o.inlineVerticalFieldOfView !== undefined && o.inlineVerticalFieldOfView !== null && s.mode !== 'inline')
            throw DE('InvalidStateError', "Failed to execute 'updateRenderState' on 'XRSession': inlineVerticalFieldOfView must not be set for an immersive session.");
        if (o.depthNear !== undefined) p.depthNear = Math.max(0, Number(o.depthNear));
        if (o.depthFar !== undefined) p.depthFar = Math.max(0, Number(o.depthFar));
        if (o.inlineVerticalFieldOfView !== undefined && o.inlineVerticalFieldOfView !== null) p.inlineVerticalFieldOfView = Math.min(Math.PI - 0.01, Math.max(0.01, Number(o.inlineVerticalFieldOfView)));
        if (o.baseLayer !== undefined) p.baseLayer = o.baseLayer;
        s.pendingRS = p;
    },
    requestReferenceSpace: function (self, a, s) {
        var t = String(a[0]);
        if (XR_SPACE_TYPES.indexOf(t) < 0) return Promise.reject(TE("Failed to execute 'requestReferenceSpace' on 'XRSession': The provided value '" + t + "' is not a valid enum value of type XRReferenceSpaceType."));
        if (s.ended) return Promise.reject(DE('InvalidStateError', "Failed to execute 'requestReferenceSpace' on 'XRSession': Session has ended."));
        if (t !== 'viewer' && s.features.indexOf(t) < 0) return Promise.reject(DE('NotSupportedError', "Failed to execute 'requestReferenceSpace' on 'XRSession': This device does not support the requested reference space type."));
        if (t === 'bounded-floor' && !(s.dev && s.dev.bounds && s.dev.floor)) return Promise.reject(DE('NotSupportedError', "Failed to execute 'requestReferenceSpace' on 'XRSession': The bounded-floor reference space is not available."));
        return Promise.resolve(xrMakeSpace(self, t));
    },
    requestAnimationFrame: function (self, a, s) {
        if (typeof a[0] !== 'function') throw TE("Failed to execute 'requestAnimationFrame' on 'XRSession': The callback provided as parameter 1 is not a function.");
        var id = ++s.rafId;
        if (s.ended) return id;
        s.rafs.push({ id: id, fn: a[0] });
        xrSchedule(self);
        return id;
    },
    cancelAnimationFrame: function (self, a, s) {
        var id = Number(a[0]);
        s.rafs.forEach(function (c) { if (c.id === id) c.cancelled = true; });
        s.rafs = s.rafs.filter(function (c) { return !c.cancelled; });
    },
    end: function (self, a, s) {
        if (s.ended) return Promise.reject(DE('InvalidStateError', "Failed to execute 'end' on 'XRSession': XRSession has already ended."));
        return xrEnd(self);
    },
    updateTargetFrameRate: function (self, a, s) { return Promise.reject(DE('InvalidStateError', 'This session does not support a frame rate.')); }
};
function xrEnd(sess) {
    var ss = R.slots(sess);
    if (ss.ended) return Promise.resolve();
    ss.ended = true;
    ss.rafs = [];
    if (ss.timer) { global.clearTimeout(ss.timer); ss.timer = 0; }
    if (XRS.immersive === sess) XRS.immersive = null;
    XRS.sessions = XRS.sessions.filter(function (x) { return x !== sess; });
    return new Promise(function (res) {
        global.setTimeout(function () {
            var E = global.XRSessionEvent;
            if (E) xrFire(sess, new E('end', { session: sess }));
            res(undefined);
        }, 0);
    });
}

/* ---- the system: navigator.xr ---- */
function xrDevFor(mode) {
    for (var i = 0; i < XRS.devices.length; i++) { var d = XRS.devices[i]; if (d.connected && d.modes.indexOf(mode) >= 0) return d; }
    return null;
}
function xrPolicyOk() {
    return !(typeof global.__cyberPermissionsPolicyAllows === 'function' && !global.__cyberPermissionsPolicyAllows('xr-spatial-tracking'));
}
impl.XRSystem = {
    isSessionSupported: function (self, a, s) {
        var mode = String(a[0]);
        if (XR_MODES.indexOf(mode) < 0) return Promise.reject(TE("Failed to execute 'isSessionSupported' on 'XRSystem': The provided value '" + mode + "' is not a valid enum value of type XRSessionMode."));
        if (mode === 'inline') return Promise.resolve(true);
        if (!xrPolicyOk()) return Promise.reject(DE('SecurityError', "Failed to execute 'isSessionSupported' on 'XRSystem': Access to the feature \"xr\" is disallowed by permissions policy."));
        return Promise.resolve(!!xrDevFor(mode));
    },
    requestSession: function (self, a, s) {
        var mode = String(a[0]), init = a[1] === undefined || a[1] === null ? {} : a[1];
        if (XR_MODES.indexOf(mode) < 0) return Promise.reject(TE("Failed to execute 'requestSession' on 'XRSystem': The provided value '" + mode + "' is not a valid enum value of type XRSessionMode."));
        var immersive = mode !== 'inline';
        var act = typeof global.__cyberTransientActivation === 'function' && global.__cyberTransientActivation();
        if (immersive && !xrPolicyOk()) return Promise.reject(DE('SecurityError', "Failed to execute 'requestSession' on 'XRSystem': Access to the feature \"xr\" is disallowed by permissions policy."));
        if (immersive && XRS.immersive) return Promise.reject(DE('InvalidStateError', "Failed to execute 'requestSession' on 'XRSystem': There is already an active, immersive XRSession."));
        if (immersive && !act) return Promise.reject(DE('SecurityError', "Failed to execute 'requestSession' on 'XRSystem': The requested session requires user activation."));
        var req = init.requiredFeatures === undefined ? [] : Array.from(init.requiredFeatures, String);
        var opt = init.optionalFeatures === undefined ? [] : Array.from(init.optionalFeatures, String);
        var dev = immersive ? xrDevFor(mode) : (XRS.devices.filter(function (d) { return d.connected; })[0] || null);
        if (immersive && !dev) return Promise.reject(DE('NotSupportedError', "Failed to execute 'requestSession' on 'XRSystem': The specified session configuration is not supported."));
        var supported = function (f) {
            if (XR_FEATURES.indexOf(f) < 0) return false;
            if (f === 'viewer') return true;
            if (!dev) return false;
            if (!immersive && ['local', 'local-floor', 'bounded-floor', 'unbounded'].indexOf(f) < 0) return false;
            return !dev.features || dev.features.indexOf(f) >= 0;
        };
        var feats = ['viewer'];
        if (immersive) feats.push('local');
        for (var i = 0; i < req.length; i++) {
            if (!supported(req[i])) return Promise.reject(DE('NotSupportedError', "Failed to execute 'requestSession' on 'XRSystem': The required feature '" + req[i] + "' is not supported."));
            if (feats.indexOf(req[i]) < 0) feats.push(req[i]);
        }
        opt.forEach(function (f) { if (supported(f) && feats.indexOf(f) < 0) feats.push(f); });
        if (!immersive && feats.some(function (f) { return f !== 'viewer'; }) && !act && req.some(function (f) { return f !== 'viewer'; }))
            return Promise.reject(DE('SecurityError', "Failed to execute 'requestSession' on 'XRSystem': The requested session requires user activation."));
        var ss = { mode: mode, dev: dev, ended: false, visibility: 'visible', rafs: [], rafId: 0, timer: 0, pendingRS: null, spaces: [],
                   features: feats, enabledFeaturesO: Object.freeze(feats.slice()), secondary: feats.indexOf('secondary-views') >= 0,
                   sensors: !immersive && feats.some(function (f) { return f !== 'viewer'; }) };
        var sess = R.create('XRSession', ss);
        ss.renderState = R.create('XRRenderState', { depthNear: 0.1, depthFar: 1000, inlineVerticalFieldOfView: immersive ? null : Math.PI / 2, baseLayer: null, layers: Object.freeze([]), passthroughFullyObscured: undefined });
        ss.inputSources = xrInputArray(sess);
        if (immersive) XRS.immersive = sess;
        XRS.sessions.push(sess);
        return new Promise(function (res) { global.setTimeout(function () { res(sess); }, 0); });
    }
};

/* ---- the WebXR Test API ---- */
function xrViewInit(v) {
    if (!v || typeof v !== 'object') throw TE('A FakeXRViewInit is required.');
    var res = v.resolution || { width: 100, height: 100 };
    return { eye: v.eye === undefined ? 'none' : String(v.eye), projectionMatrix: v.projectionMatrix ? Array.from(v.projectionMatrix, Number) : null,
             fov: v.fieldOfView || null, offset: XRM.fromInit(v.viewOffset), res: { width: +res.width || 0, height: +res.height || 0 },
             isFirstPersonObserver: !!v.isFirstPersonObserver };
}
function FakeXRDevice() { }
function FakeXRInputController() { }
var xrInputCtl = new WeakMap(), xrDevCtl = new WeakMap();
function xrInvalidate(inp) {
    /* (handedness, mode or profiles changed: a new XRInputSource, the old one removed) */
    inp.objs.forEach(function (o) { o.__stale = true; });
    var fresh = new Map();
    inp.objs.forEach(function (o, sess) { try { Object.defineProperty(o, '__stale', { value: true, configurable: true }); } catch (e) { } });
    inp.objs = fresh;
}
function xrSetPointer(inp, t) {
    var mojoFromPointer = XRM.fromInit(t);
    var mojoFromInput = inp.mode === 'tracked-pointer' ? (inp.grip || XRM.I()) : (inp.dev.viewer || XRM.I());
    inp.inputFromPointer = XRM.mul(XRM.inv(mojoFromInput), mojoFromPointer);
    inp.pointerSet = t;
}
FakeXRInputController.prototype = {
    setHandedness: function (h) { var i = xrInputCtl.get(this); i.handedness = String(h); xrInvalidate(i); },
    setTargetRayMode: function (m) { var i = xrInputCtl.get(this); i.mode = String(m); xrInvalidate(i); if (i.pointerSet) xrSetPointer(i, i.pointerSet); },
    setProfiles: function (p) { var i = xrInputCtl.get(this); i.profiles = Array.from(p || [], String); xrInvalidate(i); },
    setGripOrigin: function (t, emulated) { var i = xrInputCtl.get(this); var had = !!i.grip; i.grip = XRM.fromInit(t); i.gripEmulated = !!emulated; if (!had) xrInvalidate(i); },
    clearGripOrigin: function () { var i = xrInputCtl.get(this); if (i.grip) { i.grip = null; xrInvalidate(i); } },
    setPointerOrigin: function (t, emulated) { var i = xrInputCtl.get(this); xrSetPointer(i, t); i.pointerEmulated = !!emulated; },
    disconnect: function () { var i = xrInputCtl.get(this); i.connected = false; i.objs = new Map(); },
    reconnect: function () { var i = xrInputCtl.get(this); i.connected = true; },
    startSelection: function () { var i = xrInputCtl.get(this); i.selecting = true; i.events.push('selectstart'); },
    endSelection: function () { var i = xrInputCtl.get(this); if (!i.selecting) return; i.selecting = false; i.events.push('select', 'selectend'); },
    simulateSelect: function () { var i = xrInputCtl.get(this); i.events.push('selectstart', 'select', 'selectend'); },
    setSupportedButtons: function () { }, updateButtonState: function () { }
};
FakeXRDevice.prototype = {
    disconnect: function () {
        var d = xrDevCtl.get(this);
        d.connected = false;
        XRS.devices = XRS.devices.filter(function (x) { return x !== d; });
        var ends = XRS.sessions.filter(function (s) { return R.slots(s).dev === d; }).map(function (s) { return xrEnd(s); });
        return Promise.all(ends).then(function () { });
    },
    setViews: function (views, secondary) {
        var d = xrDevCtl.get(this);
        d.views = Array.from(views || [], xrViewInit);
        d.secondaryViews = Array.from(secondary || [], xrViewInit);
    },
    setViewerOrigin: function (t, emulated) { var d = xrDevCtl.get(this); d.viewer = XRM.fromInit(t); d.viewerEmulated = !!emulated; },
    clearViewerOrigin: function () { xrDevCtl.get(this).viewer = null; },
    setFloorOrigin: function (t) { xrDevCtl.get(this).floor = XRM.fromInit(t); },
    clearFloorOrigin: function () { xrDevCtl.get(this).floor = null; },
    setBoundsGeometry: function (b) { xrDevCtl.get(this).bounds = b ? Array.from(b).map(function (p) { return { x: +p.x || 0, z: +p.z || 0 }; }) : null; },
    simulateResetPose: function () {
        var d = xrDevCtl.get(this);
        global.setTimeout(function () {
            XRS.sessions.forEach(function (s) {
                var ss = R.slots(s);
                if (ss.dev !== d) return;
                var E = global.XRReferenceSpaceEvent;
                ss.spaces.forEach(function (sp) { if (E && sp instanceof global.XRReferenceSpace) xrFire(sp, new E('reset', { referenceSpace: sp })); });
            });
        }, 16);
    },
    simulateVisibilityChange: function (state) {
        var d = xrDevCtl.get(this), st = String(state);
        global.setTimeout(function () {
            XRS.sessions.forEach(function (s) {
                var ss = R.slots(s);
                if (ss.dev !== d || ss.ended || ss.visibility === st) return;
                ss.visibility = st;
                var E = global.XRSessionEvent;
                if (E) xrFire(s, new E('visibilitychange', { session: s }));
                if (st !== 'hidden') xrSchedule(s);
            });
        }, 0);
    },
    simulateInputSourceConnection: function (init) {
        var d = xrDevCtl.get(this), o = init || {};
        if (o.pointerOrigin === undefined || o.pointerOrigin === null) throw TE('FakeXRInputSourceInit.pointerOrigin is required.');
        var inp = { dev: d, handedness: o.handedness === undefined ? 'none' : String(o.handedness), mode: o.targetRayMode === undefined ? 'gaze' : String(o.targetRayMode),
                    profiles: Array.from(o.profiles || [], String), grip: o.gripOrigin ? XRM.fromInit(o.gripOrigin) : null, gripEmulated: false,
                    connected: true, objs: new Map(), events: [], selecting: false };
        inp.transient = inp.mode === 'screen';
        xrSetPointer(inp, o.pointerOrigin);
        if (o.selectionStarted) { inp.selecting = true; inp.events.push('selectstart'); }
        if (o.selectionClicked) inp.events.push('selectstart', 'select', 'selectend');
        d.inputs.push(inp);
        var c = Object.create(FakeXRInputController.prototype);
        xrInputCtl.set(c, inp);
        return c;
    },
    setWorld: function (w) { xrDevCtl.get(this).world = w || null; }, clearWorld: function () { xrDevCtl.get(this).world = null; }, setDepthSensingData: function () { }, clearDepthSensingData: function () { },
    setLightEstimate: function () { }
};
var XRTest = {
    simulateDeviceConnection: function (init) {
        init = init || {};
        var modes = init.supportedModes ? Array.from(init.supportedModes, String) : (init.supportsImmersive ? ['inline', 'immersive-vr'] : ['inline']);
        if (!modes.length) modes = ['inline'];
        var d = { connected: true, modes: modes, views: Array.from(init.views || [], xrViewInit), secondaryViews: Array.from(init.secondaryViews || [], xrViewInit),
                  features: init.supportedFeatures ? Array.from(init.supportedFeatures, String) : null, viewer: init.viewerOrigin ? XRM.fromInit(init.viewerOrigin) : XRM.I(),
                  viewerEmulated: false, floor: init.floorOrigin ? XRM.fromInit(init.floorOrigin) : null,
                  bounds: init.boundsCoordinates ? Array.from(init.boundsCoordinates).map(function (p) { return { x: +p.x || 0, z: +p.z || 0 }; }) : null,
                  inputs: [], maxScale: 2, world: init.world || null };
        XRS.devices.push(d);
        var c = Object.create(FakeXRDevice.prototype);
        xrDevCtl.set(c, d);
        if (XRS.system) global.setTimeout(function () { xrFire(XRS.system, new global.Event('devicechange')); }, 0);
        return Promise.resolve(c);
    },
    simulateUserActivation: function (f) { return xrActivate(f); },
    disconnectAllDevices: function () {
        var ps = XRS.devices.slice().map(function (d) {
            d.connected = false;
            return Promise.all(XRS.sessions.filter(function (s) { return R.slots(s).dev === d; }).map(xrEnd));
        });
        XRS.devices = [];
        return Promise.all(ps).then(function () { });
    },
    Debug: function () { }
};

/* ---- WebXR Hit Test: rays, hit test sources, results against the fake device's world (FakeXRWorldInit regions of
 * faces, each face's plane hit as the Chromium polyfill does) ---- */
var xrV = {
    sub: function (a, b) { return [a[0] - b[0], a[1] - b[1], a[2] - b[2]]; },
    add: function (a, b) { return [a[0] + b[0], a[1] + b[1], a[2] + b[2]]; },
    mul: function (k, a) { return [k * a[0], k * a[1], k * a[2]]; },
    dot: function (a, b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; },
    cross: function (a, b) { return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]; },
    norm: function (a) { var n = Math.hypot(a[0], a[1], a[2]) || 1; return [a[0] / n, a[1] / n, a[2] / n]; },
    dirOf: function (m, d) { return [m[0] * d[0] + m[4] * d[1] + m[8] * d[2], m[1] * d[0] + m[5] * d[1] + m[9] * d[2], m[2] * d[0] + m[6] * d[1] + m[10] * d[2]]; }
};
impl.XRRay = {
    construct: function (self, a, s) {
        var o = a[0], d = a[1];
        if (global.XRRigidTransform && o instanceof global.XRRigidTransform) {
            var m = R.slots(o).m;
            s.o = [m[12], m[13], m[14]];
            s.d = xrV.norm(xrV.dirOf(m, [0, 0, -1]));
        } else {
            var rd = function (p, def, nm) {
                if (p === undefined || p === null) return def.slice();
                if (typeof p !== 'object') throw TE("Failed to construct 'XRRay': The provided value is not of type 'DOMPointInit'.");
                return [p.x === undefined ? def[0] : Number(p.x), p.y === undefined ? def[1] : Number(p.y), p.z === undefined ? def[2] : Number(p.z), p.w === undefined ? def[3] : Number(p.w)];
            };
            var op = rd(o, [0, 0, 0, 1]), dp = rd(d, [0, 0, -1, 0]);
            if (!op.concat(dp).every(isFinite)) throw TE("Failed to construct 'XRRay': The provided value is non-finite.");
            if (dp[3] !== 0) throw TE("Failed to construct 'XRRay': direction's w component must be 0.0.");
            if (op[3] !== 1) throw TE("Failed to construct 'XRRay': origin's w component must be 1.0.");
            if (!dp[0] && !dp[1] && !dp[2]) throw TE("Failed to construct 'XRRay': direction's length must be non-zero.");
            s.o = [op[0], op[1], op[2]];
            s.d = xrV.norm([dp[0], dp[1], dp[2]]);
        }
    },
    get_origin: function (self, s) { return s.oO || (s.oO = DPRO(s.o[0], s.o[1], s.o[2], 1)); },
    get_direction: function (self, s) { return s.dO || (s.dO = DPRO(s.d[0], s.d[1], s.d[2], 0)); },
    get_matrix: function (self, s) {
        if (s.mO) return s.mO;
        /* (the transform that takes the ray along -Z from the origin to this one) */
        var z = [0, 0, -1], d = s.d, c = xrV.dot(z, d), m;
        if (c > 1 - 1e-6) m = XRM.fromPQ(s.o, [0, 0, 0, 1]);
        else if (c < -1 + 1e-6) m = XRM.fromPQ(s.o, [1, 0, 0, 0]);
        else {
            var ax = xrV.norm(xrV.cross(z, d)), ang = Math.acos(c), sn = Math.sin(ang / 2);
            m = XRM.fromPQ(s.o, [ax[0] * sn, ax[1] * sn, ax[2] * sn, Math.cos(ang / 2)]);
        }
        s.mO = new Float32Array(m);
        return s.mO;
    }
};
function xrHitWorld(dev, origin, dir, types) {
    var out = [];
    var regions = dev && dev.world && dev.world.hitTestRegions ? dev.world.hitTestRegions : [];
    regions.forEach(function (rg) {
        if (types.indexOf(rg.type) < 0) return;
        var res = [];
        (rg.faces || []).forEach(function (f) {
            var v = (f.vertices || []).map(function (p) { return [+p.x || 0, +p.y || 0, +p.z || 0]; });
            if (v.length < 3) return;
            var n = xrV.norm(xrV.cross(xrV.sub(v[1], v[0]), xrV.sub(v[2], v[0])));
            var num = xrV.dot(xrV.sub(v[0], origin), n), den = xrV.dot(dir, n);
            if (Math.abs(den) < 1e-6) return;
            var t = num / den;
            if (t < 0) return;
            var pt = xrV.add(origin, xrV.mul(t, dir));
            var y = den > 0 ? xrV.mul(-1, n) : n, zc = xrV.dot(dir, y), z;
            if (Math.abs(zc) > 1 - 1e-6) {
                var up = [0, 1, 0], right = [1, 0, 0];
                z = Math.abs(xrV.dot(up, y)) > 1 - 1e-6 ? xrV.sub(up, xrV.mul(xrV.dot(right, y), y)) : xrV.sub(up, xrV.mul(xrV.dot(up, y), y));
            } else z = xrV.mul(-1, xrV.sub(dir, xrV.mul(zc, y)));
            z = xrV.norm(z);
            var x = xrV.norm(xrV.cross(y, z));
            res.push({ t: t, m: [x[0], x[1], x[2], 0, y[0], y[1], y[2], 0, z[0], z[1], z[2], 0, pt[0], pt[1], pt[2], 1] });
        });
        res.sort(function (p, q) { return p.t - q.t; });
        res.forEach(function (r, i) { if (i === 0 || r.t !== res[i - 1].t) out.push(r); });
    });
    out.sort(function (p, q) { return p.t - q.t; });
    return out;
}
var XR_ENTITY = ['point', 'plane', 'mesh'];
function xrHitOptions(o, what, transient) {
    if (o === null || typeof o !== 'object') throw TE("Failed to execute '" + what + "' on 'XRSession': The provided value is not of type 'XRHitTestOptionsInit'.");
    if (!transient && !(o.space instanceof global.XRSpace)) throw TE("Failed to execute '" + what + "' on 'XRSession': required member space is undefined.");
    if (transient && o.profile === undefined) throw TE("Failed to execute '" + what + "' on 'XRSession': required member profile is undefined.");
    var types = o.entityTypes === undefined ? ['plane'] : Array.from(o.entityTypes, String);
    types.forEach(function (t) { if (XR_ENTITY.indexOf(t) < 0) throw TE("Failed to execute '" + what + "' on 'XRSession': The provided value '" + t + "' is not a valid enum value of type XRHitTestTrackableType."); });
    if (!types.length) throw TE("Failed to execute '" + what + "' on 'XRSession': entityTypes must not be empty.");
    var ray = o.offsetRay === undefined ? null : o.offsetRay;
    if (ray !== null && !(ray instanceof global.XRRay)) throw TE("Failed to execute '" + what + "' on 'XRSession': offsetRay is not an XRRay.");
    var rs = ray ? R.slots(ray) : { o: [0, 0, 0], d: [0, 0, -1] };
    return { space: o.space, profile: o.profile === undefined ? null : String(o.profile), types: types, ro: rs.o, rd: rs.d };
}
impl.XRSession.requestHitTestSource = function (self, a, s) {
    var o;
    try { o = xrHitOptions(a[0], 'requestHitTestSource', false); } catch (e) { return Promise.reject(e); }
    if (s.ended) return Promise.reject(DE('InvalidStateError', "Failed to execute 'requestHitTestSource' on 'XRSession': Session has ended."));
    if (s.features.indexOf('hit-test') < 0) return Promise.reject(DE('NotSupportedError', "Failed to execute 'requestHitTestSource' on 'XRSession': hit-test feature is not enabled."));
    if (R.slots(o.space).session !== self) return Promise.reject(DE('InvalidStateError', "Failed to execute 'requestHitTestSource' on 'XRSession': The space is from another session."));
    return Promise.resolve(R.create('XRHitTestSource', { session: self, opt: o, cancelled: false }));
};
impl.XRSession.requestHitTestSourceForTransientInput = function (self, a, s) {
    var o;
    try { o = xrHitOptions(a[0], 'requestHitTestSourceForTransientInput', true); } catch (e) { return Promise.reject(e); }
    if (s.ended) return Promise.reject(DE('InvalidStateError', "Failed to execute 'requestHitTestSourceForTransientInput' on 'XRSession': Session has ended."));
    if (s.features.indexOf('hit-test') < 0) return Promise.reject(DE('NotSupportedError', "Failed to execute 'requestHitTestSourceForTransientInput' on 'XRSession': hit-test feature is not enabled."));
    return Promise.resolve(R.create('XRTransientInputHitTestSource', { session: self, opt: o, cancelled: false }));
};
var xrCancel = function (self, a, s) {
    if (s.cancelled) throw DE('InvalidStateError', "Failed to execute 'cancel': The hit test source has already been cancelled.");
    s.cancelled = true;
};
impl.XRHitTestSource = { cancel: xrCancel };
impl.XRTransientInputHitTestSource = { cancel: xrCancel };
function xrRayHits(frameSlots, mojoFromSpace, opt) {
    var dev = R.slots(frameSlots.session).dev;
    if (!mojoFromSpace) return [];
    var o = XRM.point(mojoFromSpace, opt.ro[0], opt.ro[1], opt.ro[2]), d = xrV.norm(xrV.dirOf(mojoFromSpace, opt.rd));
    return xrHitWorld(dev, o, d, opt.types).map(function (h) { return R.create('XRHitTestResult', { frame: frameSlots.self, m: h.m }); });
}
impl.XRFrame.getHitTestResults = function (self, a, s) {
    xrCheckFrame(s, 'getHitTestResults');
    var src = a[0];
    if (!(src instanceof global.XRHitTestSource)) throw TE("Failed to execute 'getHitTestResults' on 'XRFrame': parameter 1 is not of type 'XRHitTestSource'.");
    var ss = R.slots(src);
    if (ss.session !== s.session) throw DE('InvalidStateError', "Failed to execute 'getHitTestResults' on 'XRFrame': The hit test source is from another session.");
    if (ss.cancelled) return [];
    s.self = self;
    return xrRayHits(s, xrMojoFrom(ss.opt.space), ss.opt);
};
impl.XRFrame.getHitTestResultsForTransientInput = function (self, a, s) {
    xrCheckFrame(s, 'getHitTestResultsForTransientInput');
    var src = a[0];
    if (!(src instanceof global.XRTransientInputHitTestSource)) throw TE("Failed to execute 'getHitTestResultsForTransientInput' on 'XRFrame': parameter 1 is not of type 'XRTransientInputHitTestSource'.");
    var ss = R.slots(src), sess = R.slots(s.session);
    if (ss.session !== s.session) throw DE('InvalidStateError', "Failed to execute 'getHitTestResultsForTransientInput' on 'XRFrame': The hit test source is from another session.");
    if (ss.cancelled) return [];
    s.self = self;
    var out = [];
    R.slots(sess.inputSources).list.forEach(function (src0) {
        var is = R.slots(src0), inp = is.inp;
        if (!inp || !inp.transient || inp.profiles.indexOf(ss.opt.profile) < 0) return;
        out.push(R.create('XRTransientInputHitTestResult', { inputSource: src0, results: Object.freeze(xrRayHits(s, xrInputTarget(inp), ss.opt)) }));
    });
    return out;
};
impl.XRHitTestResult = {
    getPose: function (self, a, s) {
        var bs = a[0];
        if (!(bs instanceof global.XRSpace)) throw TE("Failed to execute 'getPose' on 'XRHitTestResult': parameter 1 is not of type 'XRSpace'.");
        var fs = R.slots(s.frame);
        xrCheckFrame(fs, 'getPose');
        var m0 = xrMojoFrom(bs);
        if (!m0) return null;
        return xrPose('XRPose', XRM.mul(XRM.inv(m0), s.m), false);
    },
    createAnchor: function () { return Promise.reject(DE('NotSupportedError', 'Anchors are not supported.')); }
};
impl.XRTransientInputHitTestResult = {};
impl.Scheduling = { isInputPending: function () { return false; } };
/* (Audio Session: the type a page asks for kept, the state inactive; Device Posture: continuous, or what testdriver set) */
var AS_TYPES = ['auto', 'playback', 'transient', 'transient-solo', 'ambient', 'play-and-record'];
impl.AudioSession = {
    get_type: function (self, s) { return s.type || 'auto'; },
    set_type: function (self, v, s) { v = String(v); if (AS_TYPES.indexOf(v) >= 0) s.type = v; },
    get_state: function (self, s) { return 'inactive'; }
};
impl.DevicePosture = {
    get_type: function (self, s) { return s.type || 'continuous'; }
};
/* (Content Index: a registration's descriptions, by id; checked as the spec has it, no icons fetched) */
var CI_CATS = ['', 'homepage', 'article', 'video', 'audio'];
var ciTE = function (m) { return new TypeError("Failed to execute 'add' on 'ContentIndex': " + m); };
impl.ContentIndex = {
    add: function (self, a, s) {
        var d = a[0];
        if (d === null || typeof d !== 'object') return Promise.reject(ciTE("The provided value is not of type 'ContentDescription'."));
        var req = ['id', 'title', 'description', 'url'];
        for (var i = 0; i < req.length; i++) if (d[req[i]] === undefined) return Promise.reject(ciTE("Required member " + req[i] + " is undefined."));
        var id = String(d.id), title = String(d.title), desc = String(d.description), cat = d.category === undefined ? '' : String(d.category);
        if (!id || !title || !desc) return Promise.reject(ciTE('id, title and description must be non-empty.'));
        if (CI_CATS.indexOf(cat) < 0) return Promise.reject(ciTE("The provided value '" + cat + "' is not a valid enum value of type ContentCategory."));
        var base = global.location.href, icons = [];
        try {
            (d.icons === undefined ? [] : Array.from(d.icons)).forEach(function (ic) {
                if (ic === null || typeof ic !== 'object' || ic.src === undefined) throw ciTE('An icon has no src.');
                var u = new global.URL(String(ic.src), base);
                if (u.protocol !== 'https:' && u.protocol !== 'http:') throw ciTE('Invalid icon URL.');
                var o = { src: String(ic.src) };
                if (ic.sizes !== undefined) o.sizes = String(ic.sizes);
                if (ic.type !== undefined) o.type = String(ic.type);
                if (ic.label !== undefined) o.label = String(ic.label);
                icons.push(o);
            });
        } catch (e) { return Promise.reject(e instanceof TypeError ? e : ciTE('Invalid icon URL.')); }
        var url;
        try { url = new global.URL(String(d.url), base); } catch (e) { return Promise.reject(ciTE('Invalid URL.')); }
        if (url.origin !== global.location.origin || url.href.indexOf(s.scope) !== 0) return Promise.reject(ciTE('The URL must be same-origin and within the registration scope.'));
        s.entries[id] = { id: id, title: title, description: desc, category: cat, icons: icons, url: String(d.url) };
        return Promise.resolve(undefined);
    },
    delete: function (self, a, s) { delete s.entries[String(a[0])]; return Promise.resolve(undefined); },
    getAll: function (self, a, s) {
        return Promise.resolve(Object.keys(s.entries).map(function (k) { return JSON.parse(JSON.stringify(s.entries[k])); }));
    }
};
/* (Shape Detection: the image source checked (a broken image, a closed bitmap, a detached buffer: InvalidStateError); no
 * detector runs here, so nothing is found) */
var shapeDetect = function (what, a) {
    var src = a[0], DE = function (n, m) { return new global.DOMException("Failed to execute 'detect' on '" + what + "': " + m, n); };
    try {
        if (src === null || typeof src !== 'object') return Promise.reject(new TypeError("Failed to execute 'detect' on '" + what + "': The provided value is not of type 'ImageBitmapSource'."));
        if (global.ImageData && src instanceof global.ImageData) {
            var buf = src.data && src.data.buffer;
            if (!buf || buf.byteLength === 0 && src.width * src.height > 0) return Promise.reject(DE('InvalidStateError', 'The image data has been detached.'));
            return Promise.resolve([]);
        }
        if (global.ImageBitmap && src instanceof global.ImageBitmap) {
            if (src.width === 0 && src.height === 0) return Promise.reject(DE('InvalidStateError', 'The image bitmap has been closed.'));
            return Promise.resolve([]);
        }
        if (global.HTMLImageElement && src instanceof global.HTMLImageElement) {
            var isrc = src.currentSrc || src.getAttribute('src') || '';
            if (!isrc || (src.complete && src.naturalWidth === 0)) return Promise.reject(DE('InvalidStateError', 'The image element contains no image.'));
            /* (another origin's image, not CORS-checked: SecurityError) */
            try { var iu = new global.URL(isrc, global.document.baseURI); if (/^https?:$/.test(iu.protocol) && iu.origin !== global.location.origin && src.getAttribute('crossorigin') === null) return Promise.reject(DE('SecurityError', 'Source would taint origin.')); } catch (e) { }
            return Promise.resolve([]);
        }
        if (global.HTMLVideoElement && src instanceof global.HTMLVideoElement) {
            if (src.readyState === 0) return Promise.reject(DE('InvalidStateError', 'The video element has no data.'));
            return Promise.resolve([]);
        }
        if ((global.HTMLCanvasElement && src instanceof global.HTMLCanvasElement) || (global.OffscreenCanvas && src instanceof global.OffscreenCanvas)) return Promise.resolve([]);
        /* (a Blob, an SVG image, a VideoFrame: sources this detector does not take) */
        return Promise.reject(DE('NotSupportedError', 'The source type is not supported.'));
    } catch (e) { return Promise.reject(e); }
};
impl.TextDetector = { detect: function (self, a, s) { return shapeDetect('TextDetector', a); } };
R = __cyberIdlInstall(global, impl);
/* (a registration's index, sw.js's ServiceWorkerRegistration.index) */
if (R.made.ContentIndex) {
    var ciOf = new Map();
    Object.defineProperty(global, '__cyberContentIndex', { configurable: true, value: function (reg) {
        var key = reg.scope, o = ciOf.get(key);
        if (!o) { o = R.create('ContentIndex', { scope: key, entries: {} }); ciOf.set(key, o); }
        return o;
    } });
}
/* (a PictureInPictureWindow for misc_apis.js's Picture-in-Picture: its size; closed, 0 by 0) */
if (R.made.PictureInPictureWindow) {
    Object.defineProperty(global, '__cyberPiPWindow', { configurable: true, value: function (w, h) { return R.create('PictureInPictureWindow', { width: w, height: h }); } });
    Object.defineProperty(global, '__cyberPiPClose', { configurable: true, value: function (o) { var s = R.slots(o); if (s) { s.width = 0; s.height = 0; } } });
}
/* (navigator.xr: the XRSystem, [SameObject], a secure window's; its .test the WebXR Test API) */
if (R.made.XRSystem && win && global.Navigator && !Object.prototype.hasOwnProperty.call(global.Navigator.prototype, 'xr')) (function () {
    var get = function () {
        if (!XRS.system) {
            XRS.system = R.create('XRSystem', {});
            Object.defineProperty(XRS.system, 'test', { value: XRTest, writable: true, configurable: true });
        }
        return XRS.system;
    };
    Object.defineProperty(get, 'name', { value: 'get xr' });
    Object.defineProperty(global.Navigator.prototype, 'xr', { get: get, enumerable: true, configurable: true });
    if (global.__cyberSecureOnly) global.__cyberSecureOnly.push([global.Navigator.prototype, 'xr']);
})();

/* (navigator.hid: no devices here, the interface's object for pages to find) */
if (R.made.HID) (function () {
    var N = global.WorkerNavigator && typeof global.WorkerGlobalScope === 'function' && global instanceof global.WorkerGlobalScope ? global.WorkerNavigator : global.Navigator;
    var NP = N && N.prototype;
    if (!NP || Object.prototype.hasOwnProperty.call(NP, 'hid')) return;
    if (N !== global.Navigator && (global.__cyberWorkerInsecure || (typeof global.ServiceWorkerGlobalScope === 'function' && global instanceof global.ServiceWorkerGlobalScope) ||
        (typeof global.SharedWorkerGlobalScope === 'function' && global instanceof global.SharedWorkerGlobalScope))) return;
    var obj = null;
    var get = function () { if (!obj) obj = R.create('HID', {}); return obj; };
    Object.defineProperty(get, 'name', { value: 'get hid' });
    Object.defineProperty(NP, 'hid', { get: get, enumerable: true, configurable: true });
    if (global.__cyberSecureOnly && N === global.Navigator) global.__cyberSecureOnly.push([NP, 'hid']);
})();

/* (navigator.virtualKeyboard and navigator.scheduling: a window's, [SameObject]; no virtual keyboard, no input pending) */
[['virtualKeyboard', 'VirtualKeyboard'], ['scheduling', 'Scheduling'], ['audioSession', 'AudioSession'], ['devicePosture', 'DevicePosture']].forEach(function (p) {
    var C = R.made[p[1]], NP = global.Navigator && global.Navigator.prototype;
    if (!C || !NP || !win || Object.prototype.hasOwnProperty.call(NP, p[0])) return;
    var obj = null;
    var get = function () {
        if (!(this instanceof global.Navigator)) throw TE('Illegal invocation');
        if (!obj) {
            obj = R.create(p[1], p[1] === 'AudioSession' ? { type: 'auto' } : p[1] === 'DevicePosture' ? { type: 'continuous' } : { overlaysContent: false });
            /* (testdriver's set_device_posture: the type, a change event when it changes) */
            if (p[1] === 'DevicePosture') Object.defineProperty(global, '__cyberPosture', { configurable: true, value: function (t) {
                var st = R.slots(obj), nt = t || 'continuous';
                if (st.type === nt) return;
                st.type = nt;
                var ev = new global.Event('change');
                if (typeof global.__cyberDispatchTrusted === 'function') global.__cyberDispatchTrusted(obj, ev); else obj.dispatchEvent(ev);
            } });
        }
        return obj;
    };
    Object.defineProperty(get, 'name', { value: 'get ' + p[0] });
    Object.defineProperty(NP, p[0], { get: get, enumerable: true, configurable: true });
    if ((p[0] === 'virtualKeyboard' || p[0] === 'audioSession' || p[0] === 'devicePosture') && global.__cyberSecureOnly) global.__cyberSecureOnly.push([NP, p[0]]);
});
/* (navigator.bluetooth: no devices here, the interface's object for pages to find) */
if (R.made.Bluetooth) (function () {
    var N = global.WorkerNavigator && typeof global.WorkerGlobalScope === 'function' && global instanceof global.WorkerGlobalScope ? global.WorkerNavigator : global.Navigator;
    var NP = N && N.prototype;
    if (!NP || Object.prototype.hasOwnProperty.call(NP, 'bluetooth')) return;
    if (N !== global.Navigator && (global.__cyberWorkerInsecure || (typeof global.ServiceWorkerGlobalScope === 'function' && global instanceof global.ServiceWorkerGlobalScope) ||
        (typeof global.SharedWorkerGlobalScope === 'function' && global instanceof global.SharedWorkerGlobalScope))) return;
    var obj = null;
    var get = function () { if (!obj) obj = R.create('Bluetooth', {}); return obj; };
    Object.defineProperty(get, 'name', { value: 'get bluetooth' });
    Object.defineProperty(NP, 'bluetooth', { get: get, enumerable: true, configurable: true });
    if (global.__cyberSecureOnly && N === global.Navigator) global.__cyberSecureOnly.push([NP, 'bluetooth']);
})();
/* (window.documentPictureInPicture: a top-level window's, [SameObject]) */
if (R.made.DocumentPictureInPicture && win && !Object.prototype.hasOwnProperty.call(global, 'documentPictureInPicture')) (function () {
    var obj = null;
    var get = function () { if (!obj) obj = R.create('DocumentPictureInPicture', { win: null }); return obj; };
    Object.defineProperty(get, 'name', { value: 'get documentPictureInPicture' });
    Object.defineProperty(global, 'documentPictureInPicture', { get: get, enumerable: true, configurable: true });
    if (global.__cyberSecureOnly) global.__cyberSecureOnly.push('documentPictureInPicture');
})();
/* (WebUSB: navigator.usb, and its testing API's fake devices) */
if (R.made.USB) (function () {
    var N = global.WorkerNavigator && typeof global.WorkerGlobalScope === 'function' && global instanceof global.WorkerGlobalScope ? global.WorkerNavigator : global.Navigator;
    var NP = N && N.prototype;
    if (!NP || Object.prototype.hasOwnProperty.call(NP, 'usb')) return;
    /* ([Exposed=(DedicatedWorker, Window), SecureContext]: no service or shared worker's, no insecure worker's; requestDevice a window's) */
    var isW = N !== global.Navigator;
    if (isW && (global.__cyberWorkerInsecure || (typeof global.ServiceWorkerGlobalScope === 'function' && global instanceof global.ServiceWorkerGlobalScope) ||
                (typeof global.SharedWorkerGlobalScope === 'function' && global instanceof global.SharedWorkerGlobalScope))) return;
    if (isW && global.USB && global.USB.prototype) delete global.USB.prototype.requestDevice;
    var usb = null;
    var fire = function (type, dev) {
        try { usb.dispatchEvent(new global.USBConnectionEvent(type, { device: dev })); } catch (e) { }
    };
    var makeDevice = function (init, fake) {
        var rec = { init: init, fake: fake, connected: true, obj: null };
        var s = { rec: rec, opened: false, busy: false, ibusy: {}, claimed: {}, alt: {}, cur: null };
        ['usbVersionMajor', 'usbVersionMinor', 'usbVersionSubminor', 'deviceClass', 'deviceSubclass', 'deviceProtocol', 'vendorId', 'productId',
         'deviceVersionMajor', 'deviceVersionMinor', 'deviceVersionSubminor'].forEach(function (k) { s[k] = init[k] === undefined ? 0 : init[k]; });
        ['manufacturerName', 'productName', 'serialNumber'].forEach(function (k) { s[k] = init[k] === undefined ? null : String(init[k]); });
        rec.obj = R.create('USBDevice', s);
        s.configurations = usbMakeDescriptors(rec.obj, rec);
        var av = init.activeConfigurationValue;
        if (av) s.cur = (init.configurations || []).filter(function (c) { return c.configurationValue === av; })[0] || null;
        return rec;
    };
    var remove = function (rec) {
        if (!rec.connected) return;
        rec.connected = false;
        var s = R.slots(rec.obj);
        s.opened = false;
        usbState.devices = usbState.devices.filter(function (r) { return r !== rec; });
        fire('disconnect', rec.obj);
        if (rec.fake && typeof rec.fake.onclose === 'function') { try { rec.fake.onclose(); } catch (e) { } }
    };
    function FakeUSBDevice() { this.onclose = null; }
    FakeUSBDevice.prototype.disconnect = function () {
        var self = this;
        global.setTimeout(function () { usbState.devices.filter(function (r) { return r.fake === self; }).forEach(remove); }, 0);
    };
    var test = {
        onrequestdevice: undefined,
        initialize: function () { usbState.inited = true; return Promise.resolve(undefined); },
        attachToContext: function () {
            if (!usbState.inited) return Promise.reject(new Error('Call initialize() before attachToContext()'));
            return Promise.resolve(undefined);
        },
        addFakeDevice: function (init) {
            if (!usbState.inited) throw new Error('Call initialize() before addFakeDevice().');
            var fake = new FakeUSBDevice();
            global.setTimeout(function () {
                var rec = makeDevice(init || {}, fake);
                usbState.devices.push(rec);
                fire('connect', rec.obj);
            }, 0);
            return fake;
        },
        reset: function () {
            if (!usbState.inited) return Promise.reject(new Error('Call initialize() before reset().'));
            return new Promise(function (res) {
                global.setTimeout(function () { usbState.devices.slice().forEach(remove); res(); }, 0);
            });
        }
    };
    usbState.test = test;
    var get = function usb_() {
        if (!usb) {
            usb = R.create('USB', {});
            Object.defineProperty(usb, 'test', { value: test, writable: true, configurable: true });
            usbState.usb = usb;
        }
        return usb;
    };
    Object.defineProperty(get, 'name', { value: 'get usb' });
    Object.defineProperty(NP, 'usb', { get: get, enumerable: true, configurable: true });
    if (global.__cyberSecureOnly && N === global.Navigator) global.__cyberSecureOnly.push([NP, 'usb']);
})();
})();
