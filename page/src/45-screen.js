(function () {
"use strict";
var busyTimer = null;
var netState = null;
var REASON = {
1: "网络没开", 2: "密码不对", 3: "找不到这个 WiFi", 4: "连接失败",
15: "密码不对", 200: "信号太弱", 201: "扫不到这个 WiFi",
202: "正在连接", 203: "认证超时", 204: "握手超时", 205: "路由器拒绝"
};
function el(id) { return document.getElementById(id); }
function getJSON(path) {
return fetch(api(path), { cache: "no-store" }).then(function (r) {
return r.ok ? r.json() : null;
}).catch(function () { return null; });
}
function post(path, body) {
return fetch(api(path), {
method: "POST",
headers: { "Content-Type": "application/x-www-form-urlencoded" },
body: body
}).then(function (r) {
return r.json().catch(function () { return null; });
}).catch(function () { return null; });
}
function say(text) {
var m = el("tplMsg");
if (m) m.textContent = text || "";
var st = el("tplState");
if (st) {
st.textContent = text || "—";
var c = "busy";
if (text && text.charAt(0) === "✓") c = "ok";
else if (text && text.charAt(0) === "✗") c = "err";
st.className = "savestate " + c;
}
}
function busyBtn(id, on) {
var b = el(id);
if (b) b.disabled = !!on;
}
var bdTipSkip = false;
function netLine(n) {
if (!n) return "查不到联网状态（老固件没有 /api/net），看板可能取不到时间和天气。";
if (n.connected) {
return "已连接路由器 · " + (n.ssid || "—") + (n.ip ? "（" + n.ip + "）" : "") +
"，时间与天气都能正常拉取。";
}
if (!n.on) return "设备没开「连接路由器」。打开它并填一个 WiFi，看板才有时间和天气。";
if (n.trying) return "正在连接「" + (n.trying_ssid || "") + "」…";
if (n.count === 0) return "还没保存过任何 WiFi。填一个名称和密码，让设备连上路由器。";
var why = REASON[n.reason];
return "连不上路由器" + (why ? "：" + why : "") + "。换个 2.4G 网络或靠近路由器再试。";
}
function paintNet(n) {
netState = n;
var online = !!(!n || n.connected);
var box = el("bdNet");
if (box) {
box.textContent = netLine(n);
box.className = "hint";
box.style.color = online ? "" : "#B31C14";
}
var tip = el("bdTip");
if (tip) tip.hidden = online || bdTipSkip;
}
function checkNet() {
return getJSON("/api/net").then(function (n) {
paintNet(n);
if (n && n.connected && !autoFetched) {
autoFetched = true;
Promise.all([getJSON("/api/time"), getJSON("/api/weather")]).then(function (r) {
var t = r && r[0], w = r && r[1];
if (t && !t.valid) {
var unix = Math.floor(Date.now() / 1000);
post("/api/time", "unix=" + unix);
}
if (w && !w.valid) getJSON("/api/weather?fetch=1");
});
}
return n;
}).catch(function () { paintNet(null); });
}
var autoFetched = false;
function state(screen, time, wx) {
var box = el("tplData");
if (!box) return;
var parts = [];
parts.push(time && time.valid ? "时间：" + time.h + ":" + ("0" + time.mi).slice(-2) : "时间：未同步");
if (wx && wx.valid) {
parts.push("天气：" + wx.temp + "°C " + (wx.summary || ""));
} else {
parts.push("天气：还没取到");
}
if (screen) {
parts.push(screen.auto ? "自动换页：开（每 " + screen.min + " 分钟）" : "自动换页：关");
if (screen.busy) parts.push("正在刷屏…");
}
box.textContent = parts.join(" · ");
}
function fill(screen) {
if (!screen) return;
var sel = el("tplSel");
if (sel) sel.value = String(screen.tpl || 0);
var auto = el("tplAuto");
if (auto) auto.checked = !!screen.auto;
var min = el("tplMin");
if (min) min.value = String(screen.min || 0);
var city = el("tplCity");
if (city && !city.dataset.touched) city.value = screen.city || "";
var cards = document.querySelectorAll("#autoWrap .acard");
for (var i = 0; i < cards.length; i++) {
cards[i].classList.toggle("on", +cards[i].dataset.tpl === +(screen.tpl || 0));
}
}
function refresh() {
var screen = null;
getJSON("/api/screen").then(function (s) {
screen = s;
fill(s);
return Promise.all([getJSON("/api/time"), getJSON("/api/weather")]);
}).then(function (r) {
state(screen, r && r[0], r && r[1]);
}).catch(function () {});
checkNet();
}
function syncTime() {
var unix = Math.floor(Date.now() / 1000);
busyBtn("tplTime", true);
say("校时中…");
post("/api/time", "unix=" + unix).then(function (j) {
busyBtn("tplTime", false);
if (j && j.ok) {
say("✓ 已校时");
refresh();
} else {
say("✗ 校时失败");
}
});
}
function fetchWeather() {
var city = el("tplCity") ? el("tplCity").value.trim() : "";
busyBtn("tplWx", true);
say("取天气中…（最长十几秒）");
getJSON("/api/weather?fetch=1&city=" + encodeURIComponent(city)).then(function (j) {
if (!j) { busyBtn("tplWx", false); say("✗ 取天气失败"); return; }
var tries = 0;
var t = setInterval(function () {
tries++;
getJSON("/api/weather").then(function (w) {
if (!w) return;
if (w.valid && !w.busy) {
clearInterval(t);
busyBtn("tplWx", false);
say("✓ 天气已更新");
refresh();
} else if (tries > 8) {
clearInterval(t);
busyBtn("tplWx", false);
say("✗ 天气没取到 —— 先确认设备连上了 WiFi");
checkNet();
}
});
}, 1500);
});
}
function payload(extra) {
var body = "tpl=" + (el("tplSel") ? el("tplSel").value : "0") +
"&auto=" + (el("tplAuto") && el("tplAuto").checked ? "1" : "0") +
"&min=" + (el("tplMin") ? el("tplMin").value : "60") +
"&city=" + encodeURIComponent(el("tplCity") ? el("tplCity").value.trim() : "");
return extra ? body + "&" + extra : body;
}
function save() {
busyBtn("tplSave", true);
say("保存中…");
post("/api/screen", payload()).then(function (j) {
busyBtn("tplSave", false);
if (j && j.ok) {
say("✓ 已保存");
refresh();
} else {
say("✗ 保存失败");
}
});
}
window.screenApply = function () { apply(); };
function apply() {
if (netState && !netState.connected) {
say("设备还没联网，先配网再刷");
checkNet();
return;
}
busyBtn("tplShow", true);
say("开始刷屏，约 30 秒…");
post("/api/screen", payload("apply=1")).then(function (j) {
if (!j) { busyBtn("tplShow", false); say("✗ 刷屏请求失败"); return; }
if (!j.busy && j.tpl === 0) { busyBtn("tplShow", false); say("已关闭，先选一个模板"); return; }
if (busyTimer) clearInterval(busyTimer);
var tries = 0;
busyTimer = setInterval(function () {
tries++;
getJSON("/api/screen").then(function (s) {
if (!s) return;
if (!s.busy) {
clearInterval(busyTimer);
busyTimer = null;
busyBtn("tplShow", false);
say("✓ 已刷到屏上");
refresh();
} else if (tries > 40) {
clearInterval(busyTimer);
busyTimer = null;
busyBtn("tplShow", false);
say("还在刷（整帧约 30 秒，慢的话再等等）");
}
});
}, 1500);
});
}
function wireCards() {
var cards = document.querySelectorAll("#autoWrap .acard");
for (var i = 0; i < cards.length; i++) {
cards[i].addEventListener("click", function () {
for (var k = 0; k < cards.length; k++) cards[k].classList.remove("on");
this.classList.add("on");
var sel = el("tplSel");
if (sel) {
sel.value = this.dataset.tpl;
if (el("tplSave")) el("tplSave").click();
}
});
}
}
function goPair() {
if (typeof showView === "function") showView("dev");
var d = el("netDetails");
if (d) {
d.open = true;
setTimeout(function () { d.scrollIntoView({ block: "start", behavior: "smooth" }); }, 60);
}
}
function wire() {
if (!el("tplSave")) return;
if (el("tplTime")) el("tplTime").addEventListener("click", syncTime);
if (el("tplWx")) el("tplWx").addEventListener("click", fetchWeather);
if (el("tplSave")) el("tplSave").addEventListener("click", save);
if (el("tplShow")) el("tplShow").addEventListener("click", apply);
if (el("tplSel")) el("tplSel").addEventListener("change", save);
if (el("bdRecheck")) el("bdRecheck").addEventListener("click", checkNet);
if (el("bdGoPair")) el("bdGoPair").addEventListener("click", goPair);
if (el("bdTipGo")) el("bdTipGo").addEventListener("click", function () { bdTipSkip = true; goPair(); });
if (el("bdTipLater")) el("bdTipLater").addEventListener("click", function () { bdTipSkip = true; paintNet(netState); });
var city = el("tplCity");
if (city) city.addEventListener("input", function () { city.dataset.touched = "1"; });
var minSel = el("tplMin");
if (minSel) minSel.addEventListener("change", function () {
var auto = el("tplAuto");
if (auto) auto.checked = (+minSel.value !== 0);
});
refresh();
}
window.boardRefresh = function () { bdTipSkip = false; return refresh(); };
if (document.readyState === "loading") {
document.addEventListener("DOMContentLoaded", function () { wire(); wireCards(); });
} else {
wire();
wireCards();
}
})();
