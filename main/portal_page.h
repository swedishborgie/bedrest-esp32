/**
 * Setup-portal web page served at GET /.
 *
 * Plain string-literal concatenation (no escaping needed: the page contains
 * no double quotes that would break C string literals — every attribute uses
 * single quotes). Kept separate from portal_http.c so UI tweaks don't churn
 * the request-handling code.
 */
#pragma once

static const char PORTAL_HTML_PAGE[] =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>BedREST setup</title><style>"
"body{font-family:sans-serif;max-width:420px;margin:2rem auto;padding:0 1rem}"
"h1{font-size:1.3rem}label{display:block;margin-top:.8rem;font-weight:600}"
"input,select{width:100%;padding:.5rem;margin-top:.2rem;box-sizing:border-box}"
"button{margin-top:1.2rem;width:100%;padding:.7rem;background:#0a7cff;color:#fff;"
"border:0;border-radius:6px;font-size:1rem;cursor:pointer}"
".hint{color:#666;font-size:.85rem}"
"#msg{margin-top:1rem;padding:.6rem;border-radius:6px;display:none}"
"</style></head><body>"
"<h1>BedREST setup</h1>"
"<form id='f'>"
"<label>WiFi network"
"<select id='ssid' size='5'></select></label>"
"<p class='hint'>If your network isn't listed, type it below:</p>"
"<input name='ssid_manual' id='ssid_manual' maxlength='31' placeholder='SSID (overrides list)'>"
"<label>WiFi password<input name='pass' type='password' maxlength='63'></label>"
"<label>MQTT broker URI<input name='mqtt_uri' maxlength='127' placeholder='mqtt://host:1883'></label>"
"<label>MQTT username<input name='mqtt_user' maxlength='63'></label>"
"<label>MQTT password<input name='mqtt_pass' type='password' maxlength='63'></label>"
"<label>Bed MAC address<input name='bed_mac' maxlength='17' placeholder='AA:BB:CC:DD:EE:FF'>"
"<p class='hint'>Printed on the bed controller / see bedrest docs.</p></label>"
"<label>Bed label<input name='label' value='bed1' maxlength='31'></label>"
"<p class='hint'>OTA (optional): base URL of your Gitea repo API root, e.g. "
"https://git.example/api/v1/repos/OWNER/REPO — the device appends "
"/releases/latest and /releases/download/&lt;tag&gt;/bedrest-esp32.bin itself. "
"Leave blank to disable firmware updates.</p>"
"<label>Firmware update base URL<input name='ota_url_base' maxlength='159' placeholder='https://git.example/api/v1/repos/OWNER/REPO'></label>"
"<label>Firmware update token (optional)<input name='ota_token' type='password' maxlength='63' placeholder='read-only PAT for private repos'></label>"
"<button type='submit'>Save &amp; reboot</button>"
"</form>"
"<div id='msg'></div>"
"<script>"
"fetch('/scan').then(r=>r.json()).then(list=>{"
"  const sel=document.getElementById('ssid');"
"  list.forEach(n=>{const o=document.createElement('option');o.text=n;sel.add(o);});"
"}).catch(()=>{});"
"document.getElementById('f').addEventListener('submit',e=>{"
"  e.preventDefault();"
"  const fd=new FormData(e.target);"
"  const manual=fd.get('ssid_manual');"
"  const ssid=(manual&&manual.trim())?manual:document.getElementById('ssid').value;"
"  if(!ssid){alert('Pick or type an SSID');return;}"
"  fetch('/save',{method:'POST',body:JSON.stringify({"
"    ssid:ssid,pass:fd.get('pass'),mqtt_uri:fd.get('mqtt_uri'),"
"    mqtt_user:fd.get('mqtt_user'),mqtt_pass:fd.get('mqtt_pass'),"
"    bed_mac:fd.get('bed_mac'),label:fd.get('label'),"
"    ota_url_base:fd.get('ota_url_base'),ota_token:fd.get('ota_token')})})"
"  .then(r=>r.json()).then(j=>{"
"    const m=document.getElementById('msg');m.style.display='block';"
"    if(j.ok){m.textContent='Saved! Device is rebooting...';m.style.background='#dfd';}"
"    else{m.textContent='Error: '+(j.error||'unknown');m.style.background='#fdd';}"
"  }).catch(()=>{alert('Save failed');});"
"});"
"</script></body></html>";

