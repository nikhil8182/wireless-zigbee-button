#!/usr/bin/env python3
"""
Zigbee Hub Dashboard v2
Reads JSON events from ESP32-C6 Coordinator over serial.
Serves real-time web dashboard + bridges to Home Assistant.
"""

import serial
import requests
import threading
import json
import time
from datetime import datetime
from flask import Flask, render_template_string, jsonify, Response

# ─── Config ───
SERIAL_PORT = "/dev/cu.usbmodem1101"
BAUD_RATE = 115200
HA_HOST = "http://192.168.0.197:8123"
HA_TOKEN = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJmYzczZWY4NzE1MjE0YTllODA3N2ZkZWQwNzllYWMzMiIsImlhdCI6MTc3MzIyMjc4NiwiZXhwIjoyMDg4NTgyNzg2fQ.foseJ3FHPRHfaWTDENuQIYk_XVPOk_lMLD6_IaEDQFE"
HA_ENTITY = "light.1hrb_mb_relay_light"
HEADERS = {"Authorization": f"Bearer {HA_TOKEN}", "Content-Type": "application/json"}

# ─── State ───
hub = {
    "event": "BOOT", "light": False, "toggles": 0, "devices": 0,
    "pan_id": "—", "channel": 0, "frequency": 0,
    "short_addr": "—", "ieee_addr": "—", "ext_pan_id": "—",
    "free_heap": 0, "min_heap": 0, "uptime": 0,
    "role": "coordinator", "profile": "—", "stack": "—",
    "security": "—", "data_rate": "—", "tx_power": "—", "max_children": 0,
    "rssi": 0, "lqi": 0,
}
ha_state = {"state": "unknown", "connected": False, "latency_ms": 0}
channels = []
serial_ok = False
log_entries = []
sse_clients = []
boot_time = time.time()

app = Flask(__name__)


def add_log(msg, level="info"):
    ts = datetime.now().strftime("%H:%M:%S")
    entry = {"time": ts, "msg": msg, "level": level}
    log_entries.insert(0, entry)
    if len(log_entries) > 100:
        del log_entries[100:]
    push_sse("update")


def push_sse(msg):
    for q in sse_clients:
        try:
            q.append(f"data: {msg}\n\n")
        except:
            pass


def ha_get():
    try:
        r = requests.get(f"{HA_HOST}/api/states/{HA_ENTITY}", headers=HEADERS, timeout=5)
        if r.status_code == 200:
            ha_state["state"] = r.json().get("state", "unknown")
            ha_state["connected"] = True
            return ha_state["state"]
    except:
        ha_state["connected"] = False
    return "unknown"


def ha_call(service):
    try:
        t = time.time()
        r = requests.post(f"{HA_HOST}/api/services/light/{service}",
                          json={"entity_id": HA_ENTITY}, headers=HEADERS, timeout=5)
        ha_state["latency_ms"] = int((time.time() - t) * 1000)
        ha_state["connected"] = True
        add_log(f"HA {service} → {r.status_code} ({ha_state['latency_ms']}ms)")
        time.sleep(0.3)
        ha_get()
    except Exception as e:
        ha_state["connected"] = False
        add_log(f"HA error: {e}", "error")


def serial_reader():
    global serial_ok
    while True:
        try:
            ser = serial.Serial(SERIAL_PORT, BAUD_RATE, timeout=1)
            serial_ok = True
            add_log(f"Serial connected: {SERIAL_PORT}")
            while True:
                line = ser.readline().decode("utf-8", errors="replace").strip()
                if not line:
                    continue
                if line.startswith("EVT:"):
                    try:
                        data = json.loads(line[4:])
                        event = data.get("event", "")
                        hub.update(data)

                        if event == "TOGGLE":
                            add_log(f"Toggle #{data.get('toggles',0)} → Light {'ON' if data.get('light') else 'OFF'}")
                            ha_call("toggle")
                        elif event == "JOINED":
                            add_log(f"Device joined: {data.get('detail','')}")
                        elif event == "FORMED":
                            add_log("Zigbee network formed")
                        elif event == "OPEN":
                            add_log("Network open for joining")
                        elif event == "CLOSED":
                            add_log("Join window closed")
                        elif event == "SWITCH_LOST":
                            add_log("Device DISCONNECTED! Out of range?", "error")
                        elif event == "SWITCH_RECONNECTED":
                            add_log("Device reconnected!")
                        elif event == "DEVICE_INFO":
                            add_log(f"Device info: {data.get('detail','')}")
                        elif event == "SCAN":
                            channels.clear()
                            channels.extend(data.get("channels", []))
                        elif event == "REBOOT":
                            add_log("Hub rebooted")
                        push_sse("update")
                    except json.JSONDecodeError:
                        pass
        except serial.SerialException:
            serial_ok = False
            add_log("Serial disconnected", "error")
            push_sse("update")
            time.sleep(3)
        except Exception as e:
            add_log(f"Error: {e}", "error")
            time.sleep(3)


@app.route("/")
def index():
    return render_template_string(HTML)


@app.route("/api/state")
def api_state():
    return jsonify({
        "hub": hub, "ha": ha_state, "serial": serial_ok,
        "channels": channels,
        "log": log_entries[:50], "server_uptime": int(time.time() - boot_time),
    })


@app.route("/api/toggle", methods=["POST"])
def api_toggle():
    add_log("Dashboard → TOGGLE")
    ha_call("toggle")
    return jsonify({"ok": True})


@app.route("/api/on", methods=["POST"])
def api_on():
    add_log("Dashboard → ON")
    ha_call("turn_on")
    return jsonify({"ok": True})


@app.route("/api/off", methods=["POST"])
def api_off():
    add_log("Dashboard → OFF")
    ha_call("turn_off")
    return jsonify({"ok": True})


@app.route("/api/events")
def sse():
    def stream():
        q = []
        sse_clients.append(q)
        try:
            while True:
                while q:
                    yield q.pop(0)
                time.sleep(0.1)
        finally:
            sse_clients.remove(q)
    return Response(stream(), mimetype="text/event-stream")


HTML = r"""
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>Zigbee Hub</title>
<style>
*{margin:0;padding:0;box-sizing:border-box}
body{font-family:'SF Mono','Fira Code',monospace;background:#09090b;color:#d4d4d8;min-height:100vh}
.hdr{background:#18181b;border-bottom:1px solid #27272a;padding:16px 24px;display:flex;justify-content:space-between;align-items:center}
.hdr h1{font-size:18px;color:#fff;letter-spacing:1px}.hdr h1 b{color:#4ade80}
.hdr-r{font-size:11px;color:#71717a}
.g{display:grid;grid-template-columns:repeat(auto-fit,minmax(320px,1fr));gap:14px;padding:16px 24px;max-width:1440px;margin:0 auto}
.c{background:#18181b;border:1px solid #27272a;border-radius:10px;padding:18px}
.c:hover{border-color:#3f3f46}
.ct{font-size:10px;text-transform:uppercase;letter-spacing:2px;color:#52525b;margin-bottom:14px;font-weight:600}
.r{display:flex;justify-content:space-between;padding:5px 0;border-bottom:1px solid #1c1c1e;font-size:12px}
.r:last-child{border:none}
.rl{color:#71717a}.rv{color:#e4e4e7;font-weight:500}
.rv.g{color:#4ade80}.rv.r{color:#f87171}.rv.b{color:#60a5fa}.rv.y{color:#fbbf24}
.dot{display:inline-block;width:7px;height:7px;border-radius:50%;margin-right:5px}
.dot-g{background:#4ade80;box-shadow:0 0 6px #4ade8055}
.dot-r{background:#f87171;box-shadow:0 0 6px #f8717155}
.dot-b{background:#60a5fa;box-shadow:0 0 6px #60a5fa55}
.led{width:48px;height:48px;border-radius:50%;margin:0 auto 12px;transition:.3s}
.led-on{background:radial-gradient(circle at 35% 35%,#86efac,#16a34a);box-shadow:0 0 24px #4ade8055}
.led-off{background:#27272a}
.li{font-size:56px;text-align:center;transition:.3s}
.li-on{color:#fbbf24;text-shadow:0 0 30px #fbbf2444}
.li-off{color:#3f3f46}
.bg{display:flex;gap:8px;margin-top:14px}
.bn{flex:1;padding:10px;border:1px solid #3f3f46;border-radius:8px;background:#1c1c1e;color:#fff;font-family:inherit;font-size:12px;cursor:pointer;text-align:center;transition:.15s}
.bn:hover{background:#27272a}.bn:active{transform:scale(.97)}
.bn-t{border-color:#4ade80;color:#4ade80}.bn-t:hover{background:#4ade8012}
.bn-on{border-color:#fbbf24;color:#fbbf24}.bn-on:hover{background:#fbbf2412}
.bn-off{border-color:#f87171;color:#f87171}.bn-off:hover{background:#f8717112}
.num{font-size:32px;font-weight:700;color:#fff;line-height:1}
.numl{font-size:10px;color:#52525b;margin-top:3px}
.sr{display:flex;gap:16px;text-align:center;margin-top:10px}
.si{flex:1}
.dc{background:#1c1c1e;border:1px solid #27272a;border-radius:8px;padding:10px;margin-top:6px;font-size:12px}
.lb{max-height:260px;overflow-y:auto;font-size:11px}
.le{padding:3px 0;border-bottom:1px solid #1c1c1e;display:flex;gap:8px}
.lt{color:#52525b;min-width:56px}.lm{color:#a1a1aa}
.le-e .lm{color:#f87171}
.fw{grid-column:1/-1}
::-webkit-scrollbar{width:3px}::-webkit-scrollbar-track{background:#18181b}::-webkit-scrollbar-thumb{background:#3f3f46;border-radius:3px}
</style>
</head>
<body>
<div class="hdr">
  <h1>ZIGBEE <b>HUB</b></h1>
  <div class="hdr-r"><span id="up">0s</span> · <span id="ss">—</span></div>
</div>
<div class="g">

  <div class="c">
    <div class="ct">Hub Status</div>
    <div id="led" class="led led-off"></div>
    <div id="rows-hub"></div>
  </div>

  <div class="c">
    <div class="ct">Lamp · Home Assistant</div>
    <div class="li li-off" id="li">💡</div>
    <div style="text-align:center">
      <div style="font-size:20px;font-weight:700" id="ha-s">—</div>
      <div style="font-size:11px;color:#52525b;margin-top:4px"><span id="ha-c">—</span> · <span id="ha-l">—</span></div>
    </div>
    <div class="bg">
      <button class="bn bn-t" onclick="api('toggle')">TOGGLE</button>
      <button class="bn bn-on" onclick="api('on')">ON</button>
      <button class="bn bn-off" onclick="api('off')">OFF</button>
    </div>
  </div>

  <div class="c">
    <div class="ct">Network</div>
    <div id="rows-net"></div>
  </div>

  <div class="c">
    <div class="ct">Radio</div>
    <div id="rows-radio"></div>
  </div>

  <div class="c">
    <div class="ct">Statistics</div>
    <div class="sr">
      <div class="si"><div class="num" id="n-dev">0</div><div class="numl">Devices</div></div>
      <div class="si"><div class="num" id="n-tog">0</div><div class="numl">Toggles</div></div>
      <div class="si"><div class="num" id="n-heap">0</div><div class="numl">Free KB</div></div>
      <div class="si"><div class="num" id="n-lat">—</div><div class="numl">HA ms</div></div>
    </div>
  </div>

  <div class="c">
    <div class="ct">Signal Strength / Range</div>
    <div style="text-align:center;margin:8px 0">
      <div style="font-size:42px;font-weight:700;color:#fff" id="rssi-val">— dBm</div>
      <div style="font-size:12px;color:#52525b;margin-top:2px">RSSI</div>
    </div>
    <div style="background:#27272a;border-radius:6px;height:12px;margin:12px 0;overflow:hidden">
      <div id="rssi-bar" style="height:100%;border-radius:6px;transition:width .3s,background .3s;width:0%"></div>
    </div>
    <div style="display:flex;justify-content:space-between;font-size:10px;color:#52525b">
      <span>Weak</span><span>Strong</span>
    </div>
    <div style="margin-top:14px" id="rows-signal"></div>
  </div>

  <div class="c">
    <div class="ct">System</div>
    <div id="rows-sys"></div>
  </div>

  <div class="c">
    <div class="ct">Zigbee Channel Scan (2.4 GHz)</div>
    <div id="channel-scan" style="display:flex;align-items:flex-end;gap:3px;height:80px;margin:8px 0"></div>
    <div style="display:flex;justify-content:space-between;font-size:9px;color:#52525b;margin-top:4px">
      <span>Ch 11</span><span>Ch 15</span><span>Ch 20</span><span>Ch 26</span>
    </div>
    <div style="font-size:10px;color:#52525b;margin-top:8px">
      Green = our channel | Yellow = activity detected | Gray = quiet
    </div>
    <div style="font-size:10px;color:#71717a;margin-top:4px">
      Philips Hue typically uses Ch 11, 15, 20, or 25
    </div>
  </div>

  <div class="c fw">
    <div class="ct">Event Log</div>
    <div class="lb" id="log"></div>
  </div>
</div>

<script>
function api(a){fetch('/api/'+a,{method:'POST'}).then(()=>load())}
function row(l,v,cls){return'<div class="r"><span class="rl">'+l+'</span><span class="rv'+(cls?' '+cls:'')+'">'+v+'</span></div>'}
function load(){
  fetch('/api/state').then(r=>r.json()).then(s=>{
    const h=s.hub, ha=s.ha;
    // Header
    let m=Math.floor(s.server_uptime/60),sec=s.server_uptime%60;
    document.getElementById('up').textContent=m>0?m+'m '+sec+'s':sec+'s';
    document.getElementById('ss').innerHTML=s.serial?'<span class="dot dot-g"></span>Serial':'<span class="dot dot-r"></span>Serial';
    // LED
    document.getElementById('led').className='led '+(h.light?'led-on':'led-off');
    // Hub
    let ev=h.event||'—';
    let evCls=ev=='TOGGLE'?'g':ev=='JOINED'?'b':'';
    let swConn=h.switch_connected;
    document.getElementById('rows-hub').innerHTML=
      row('Switch',swConn?'<span class="dot dot-g"></span>Connected':'<span class="dot dot-r"></span>Disconnected',swConn?'g':'r')+
      row('Event',ev,evCls)+
      row('Light',h.light?'ON':'OFF',h.light?'g':'r')+
      row('Devices',h.devices)+
      row('PAN ID',h.pan_id)+
      row('Channel',h.channel+' ('+h.frequency+' MHz)')+
      row('Uptime',h.uptime+'s');
    // Net
    document.getElementById('rows-net').innerHTML=
      row('Role','Coordinator (ZC)')+
      row('PAN ID',h.pan_id)+
      row('Ext PAN',h.ext_pan_id)+
      row('Short Addr',h.short_addr)+
      row('IEEE Addr',h.ieee_addr)+
      row('Channel',h.channel)+
      row('Frequency',h.frequency+' MHz')+
      row('Max Children',h.max_children)+
      row('Profile',h.profile)+
      row('Security',h.security);
    // Radio
    document.getElementById('rows-radio').innerHTML=
      row('Standard','IEEE 802.15.4')+
      row('Data Rate',h.data_rate)+
      row('TX Power',h.tx_power)+
      row('Sensitivity','-100 dBm')+
      row('Modulation','O-QPSK / DSSS')+
      row('Band','2.4 GHz ISM')+
      row('Range','~100m outdoor / ~30m indoor')+
      row('Stack',h.stack)+
      row('Mesh','Yes (65,535 max nodes)');
    // Stats
    document.getElementById('n-dev').textContent=h.devices;
    document.getElementById('n-tog').textContent=h.toggles;
    document.getElementById('n-heap').textContent=Math.round(h.free_heap/1024);
    document.getElementById('n-lat').textContent=ha.latency_ms||'—';
    // Signal
    let rssi=h.rssi||0, lqi=h.lqi||0;
    document.getElementById('rssi-val').textContent=rssi+' dBm';
    // RSSI bar: -100=0%, -30=100%
    let pct=Math.max(0,Math.min(100,((rssi+100)/70)*100));
    let bar=document.getElementById('rssi-bar');
    bar.style.width=pct+'%';
    bar.style.background=pct>60?'#4ade80':pct>30?'#fbbf24':'#f87171';
    // Quality label
    let quality=pct>70?'Excellent':pct>50?'Good':pct>30?'Fair':'Weak';
    // Distance estimate (log-distance path loss model)
    // RSSI = -40 - 10*n*log10(d), n=2.5 for indoor, RSSI_ref=-40 at 1m
    let dist=rssi<0?Math.pow(10,((-40-rssi)/(10*2.5))):0;
    let distStr=dist<1?'< 1m':dist<10?dist.toFixed(1)+'m':Math.round(dist)+'m';
    document.getElementById('rows-signal').innerHTML=
      row('RSSI',rssi+' dBm',pct>60?'g':pct>30?'y':'r')+
      row('LQI',lqi+' / 255')+
      row('Quality',quality,pct>60?'g':pct>30?'y':'r')+
      row('Est. Distance',distStr)+
      row('Signal',pct.toFixed(0)+'%')+
      row('Note','Move switch away to test range');
    // Device list from hub
    let dl=h.device_list||[];
    let devHtml='';
    if(dl.length==0){devHtml='<div style="color:#52525b;font-size:12px">No devices joined yet. Reset a Zigbee device nearby to pair.</div>';}
    else{dl.forEach((d,i)=>{
      let icon=d.type=='switch'?'🔘':d.type=='light'||d.type=='dimmable_light'||d.type=='color_light'?'💡':'📡';
      let statusDot=d.active?'<span class="dot dot-g"></span>':'<span class="dot dot-r"></span>';
      devHtml+='<div class="dc">'+
        '<div style="display:flex;justify-content:space-between;align-items:center">'+
        '<span style="color:#4ade80;font-weight:600">'+icon+' '+d.addr+'</span>'+
        '<span style="font-size:11px">'+statusDot+(d.active?'Active':'Inactive')+'</span></div>'+
        '<div style="font-size:11px;color:#71717a;margin-top:4px">'+
        'IEEE: '+d.ieee+' | EP: '+d.ep+' | Type: <span style="color:#e4e4e7">'+d.type+'</span> | Last: '+d.last_seen+'s ago</div></div>';
    });}
    document.getElementById('device-list').innerHTML=devHtml;
    // System
    document.getElementById('rows-sys').innerHTML=
      row('Free Heap',Math.round(h.free_heap/1024)+' KB')+
      row('Min Heap',Math.round(h.min_heap/1024)+' KB')+
      row('ESP-IDF','v5.4.1')+
      row('Chip','ESP32-C6FH4')+
      row('CPU','160 MHz RISC-V')+
      row('Flash','4 MB')+
      row('SRAM','437 KB');
    // HA
    let st=(ha.state||'unknown').toUpperCase();
    document.getElementById('ha-s').textContent=st;
    document.getElementById('li').className='li '+(ha.state=='on'?'li-on':'li-off');
    document.getElementById('ha-c').innerHTML=ha.connected?'<span class="dot dot-g"></span>Connected':'<span class="dot dot-r"></span>Offline';
    document.getElementById('ha-l').textContent=(ha.latency_ms||0)+'ms';
    // Channel scan
    let chs=s.channels||[];
    let csEl=document.getElementById('channel-scan');
    if(chs.length>0){
      csEl.innerHTML=chs.map(c=>{
        let h=Math.max(4,Math.min(80,((c.energy+100)/60)*80));
        let clr=c.ours?'#4ade80':c.energy>-80?'#fbbf24':'#3f3f46';
        return '<div title="Ch '+c.ch+' ('+c.freq+' MHz): '+c.energy+' dBm" style="flex:1;height:'+h+'px;background:'+clr+';border-radius:2px;min-width:8px;transition:height .3s"></div>';
      }).join('');
    }
    // Log
    document.getElementById('log').innerHTML=s.log.map(l=>
      '<div class="le'+(l.level=='error'?' le-e':'')+'"><span class="lt">'+l.time+'</span><span class="lm">'+l.msg+'</span></div>'
    ).join('');
  });
}
const es=new EventSource('/api/events');
es.onmessage=()=>load();
load();
setInterval(load,3000);
</script>
</body>
</html>
"""

if __name__ == "__main__":
    ha_get()
    add_log("Dashboard v2 starting...")
    threading.Thread(target=serial_reader, daemon=True).start()
    print("\n" + "=" * 50)
    print("  Zigbee Hub Dashboard v2")
    print("=" * 50)
    print(f"  Serial:    {SERIAL_PORT}")
    print(f"  HA:        {HA_HOST}")
    print(f"  Dashboard: http://localhost:5555")
    print("=" * 50 + "\n")
    app.run(host="0.0.0.0", port=5555, debug=False, threaded=True)
