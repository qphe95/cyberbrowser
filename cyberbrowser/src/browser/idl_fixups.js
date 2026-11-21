/*
 * idl_fixups.js - the last setup step of a realm: the interface objects the
 * engine made (natively or in JS) given WebIDL's property shapes (WebIDL
 * 3.7): the global's property for each not enumerable, the interface
 * object's prototype property not writable, enumerable or configurable, and
 * the prototype's constructor not enumerable.  Installed last by
 * platform_api_install (browser/platform_api.c), as fn(global, window).
 */
(function (global, win) {
'use strict';
var names = Object.getOwnPropertyNames(global);
for (var i = 0; i < names.length; i++) {
    var k = names[i];
    if (!/^[A-Z]/.test(k) || k.slice(0, 2) === '__') continue;
    var d = Object.getOwnPropertyDescriptor(global, k);
    if (!d || !('value' in d) || typeof d.value !== 'function') continue;
    var C = d.value, pd = Object.getOwnPropertyDescriptor(C, 'prototype');
    if (!pd || !('value' in pd) || pd.value === null || typeof pd.value !== 'object') continue;
    var P = pd.value, cd = Object.getOwnPropertyDescriptor(P, 'constructor');
    if (!cd || cd.value !== C) continue;
    try { if (d.enumerable && d.configurable) Object.defineProperty(global, k, { enumerable: false }); } catch (e) { }
    try { if (pd.configurable || pd.writable) Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false }); } catch (e) { }
    try { if (cd.enumerable && cd.configurable) Object.defineProperty(P, 'constructor', { enumerable: false }); } catch (e) { }
}
})
