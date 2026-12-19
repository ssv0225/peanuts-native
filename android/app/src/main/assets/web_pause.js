// The Switch browser's offline-page interface (window.nx) and controller for the Android WebView (WebPause.java, dm/host/hle_web.c). Prepended to the page's entry HTML
// and loaded with loadDataWithBaseURL, so it is installed before the page's own scripts. The page calls nx.addEventListener("message") and nx.sendMessage; the host
// delivers messages with __nxDispatch and sets the virtual gamepad with __nxPad; __nxKey sends the DOM key events the page reads. The same file is injected by the
// Chromium harness (dm/tools tests), so a change is one file.
(function () {
	'use strict';
	if (window.nx && window.__nxPad) return;

	var listeners = [], pending = [];
	function deliver(text) {
		var ev = { type: 'message', data: text };
		for (var i = 0; i < listeners.length; i++) {
			try { listeners[i](ev); } catch (e) { if (window.console) console.error(e); }
		}
	}
	function reportReady() {
		try { if (window.__nx && window.__nx.ready) window.__nx.ready(); } catch (e) { }
	}

	// window.nx: the browser's extension the offline pages use. The footer and the cursor are browser chrome only: no-ops are enough for the page's behaviour.
	window.nx = {
		addEventListener: function (type, fn) {
			if (type !== 'message' || typeof fn !== 'function') return;
			listeners.push(fn);
			while (pending.length) deliver(pending.shift());
			reportReady();
		},
		removeEventListener: function (type, fn) {
			if (type !== 'message') return;
			for (var i = listeners.length - 1; i >= 0; i--) if (listeners[i] === fn) listeners.splice(i, 1);
		},
		sendMessage: function (m) {
			try { if (window.__nx && window.__nx.sendMessage) window.__nx.sendMessage(String(m == null ? '' : m)); } catch (e) { }
		},
		setCursorScrollSpeed: function () { },
		footer: { unsetAssign: function () { }, setAssign: function () { }, setText: function () { } },
		endApplet: function () {
			try { if (window.__nx && window.__nx.ended) window.__nx.ended(0); } catch (e) { }
		}
	};

	// A host message: before the page registers its listener it waits here (the host sends only after ready, but a page may register late).
	window.__nxDispatch = function (text) {
		if (listeners.length) deliver(String(text)); else pending.push(String(text));
	};

	// navigator.getGamepads()[0] as the Switch browser presents it: the page polls B 0, − 8 and + 9.
	var buttons = [];
	for (var i = 0; i < 16; i++) buttons.push({ pressed: false, touched: false, value: 0 });
	var pad = { id: 'Switch', index: 0, connected: true, mapping: 'standard', timestamp: 0, axes: [0, 0, 0, 0], buttons: buttons };
	var pads = [pad, null, null, null];
	try { Object.defineProperty(navigator, 'getGamepads', { configurable: true, value: function () { return pads; } }); }
	catch (e) { navigator.getGamepads = function () { return pads; }; }
	window.__nxPad = function (i, on) {
		var b = buttons[i];
		if (!b) return;
		b.pressed = !!on;
		b.value = on ? 1 : 0;
		pad.timestamp = (window.performance && performance.now) ? performance.now() : Date.now();
	};

	// A DOM key on the focused element (bubbling, so #all and the focused button both hear it): the page reads keyCode.
	window.__nxKey = function (code, down) {
		var el = document.activeElement || document.getElementById('all') || document.body;
		if (!el) return;
		var name = code === 32 ? ' ' : code === 37 ? 'ArrowLeft' : code === 38 ? 'ArrowUp' : code === 39 ? 'ArrowRight' : code === 40 ? 'ArrowDown' : 'Unidentified';
		var ev;
		try { ev = new KeyboardEvent(down ? 'keydown' : 'keyup', { key: name, code: name, keyCode: code, which: code, bubbles: true, cancelable: true }); }
		catch (e) { ev = document.createEvent('Event'); ev.initEvent(down ? 'keydown' : 'keyup', true, true); }
		if (ev.keyCode !== code) {
			try {
				Object.defineProperty(ev, 'keyCode', { get: function () { return code; } });
				Object.defineProperty(ev, 'which', { get: function () { return code; } });
			} catch (e) { }
		}
		el.dispatchEvent(ev);
	};

	// The page's own end: window.close() is exit reason 4 (the WebView itself is not torn down).
	try {
		window.close = function () {
			try { if (window.__nx && window.__nx.ended) window.__nx.ended(4); } catch (e) { }
		};
	} catch (e) { }

	// The page's look as on the Switch: the browser's sans-serif default with the Nintendo extension font for its button icons (the page's private-use
	// characters, U+E000-E1FF: "Press A", "Spin the stick"), and no focus ring when the page asks for none (the Switch's browser honours
	// meta[name=focus-ring-visibility]=hidden). Android draws its own gold focus box around the focused button, which the page's own :focus border does not want.
	// The font is the host's stand-in (GameFonts: assets/fonts/nintendo_ext.ttf, served at the same URL web_apple.m uses).
	var pageLook = function () {
		var m = document.querySelector('meta[name="focus-ring-visibility"]');
		var s = document.createElement('style');
		s.textContent = '@font-face{font-family:"dm-nx-ext";src:url("/__dm_font/nintendo_ext.ttf");unicode-range:U+E000-E1FF}'
			+ 'html{font-family:"dm-nx-ext",-apple-system,"Helvetica Neue",Helvetica,Arial,sans-serif;-webkit-tap-highlight-color:transparent}'
			+ (m && m.content === 'hidden' ? ':focus{outline:none!important}' : '');
		(document.head || document.documentElement).appendChild(s);
	};
	if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', pageLook, { once: true }); else pageLook();

	// A page that registers no message listener still counts as ready once its document is parsed.
	document.addEventListener('DOMContentLoaded', reportReady, { once: true });

})();
