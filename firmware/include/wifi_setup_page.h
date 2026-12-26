/*
 * wifi_setup_page.h —— 手机配网页内嵌页面（HTML/CSS/原生 JS，全部离线内嵌，无 CDN/外网/外部字体/图标字体）。
 *
 * 依据 docs/26 §4、docs/04 附录 wifi-setup-draft：
 *   - 现代智能家居风格、中文界面、手机竖屏优先。
 *   - 内嵌 SVG 智能门锁图标、设备名、网络配置标题、WiFi 名称、密码显示/隐藏、网关地址、端口(默认4001)、
 *     “保留原 WiFi 只修改网关”模式（仅已有配置时可用）、保存并连接、取消配网、步骤提示、错误/提交反馈。
 *   - 通过 fetch 以 application/x-www-form-urlencoded 提交 /configure 与 /cancel，按状态码展示中文反馈；
 *     客户端做基础校验。提交 202 后提示“已收到，正在试连，热点将断开，D1 重新快闪表示需重连修改”。
 *
 * 模板占位符（服务端替换）：{{TOKEN}}（hex，无注入风险）、{{AP_SSID}}、{{HAS_CONFIG}}（1/0）、
 *   {{LAST_RESULT}}（服务端自控且脱敏的文本，不得含尖括号/引号等 HTML 元字符）。
 *
 * 本头文件仅提供 static 模板与 static 渲染函数；只被需要生成页面的编译单元包含（避免未用告警）。
 */
#ifndef WIFI_SETUP_PAGE_H
#define WIFI_SETUP_PAGE_H

#include <stddef.h>
#include <string.h>

static const char wifi_setup_page_html[] =
"<!DOCTYPE html>\n"
"<html lang='zh-CN'>\n"
"<head>\n"
"<meta charset='utf-8'>\n"
"<meta name='viewport' content='width=device-width,initial-scale=1,maximum-scale=1'>\n"
"<title>智能门锁 · 网络配置</title>\n"
"<style>\n"
":root{--pri:#4f46e5;--pri2:#0ea5e9;--bg:#eef2ff;--card:#ffffff;--ink:#1e293b;--mute:#64748b;--line:#e2e8f0;--ok:#059669;--err:#dc2626;--warn:#d97706;}\n"
"*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}\n"
"html,body{margin:0;padding:0}\n"
"body{min-height:100vh;background:linear-gradient(160deg,#eef2ff 0%,#e0f2fe 55%,#f0fdfa 100%);color:var(--ink);font-family:-apple-system,BlinkMacSystemFont,'Segoe UI','PingFang SC','Hiragino Sans GB','Microsoft YaHei',sans-serif;display:flex;justify-content:center;align-items:flex-start;padding:22px 14px 40px}\n"
".wrap{width:100%;max-width:430px}\n"
".brand{display:flex;flex-direction:column;align-items:center;gap:10px;margin:6px 0 18px}\n"
".logo{width:78px;height:78px;border-radius:22px;background:linear-gradient(150deg,var(--pri),var(--pri2));display:flex;align-items:center;justify-content:center;box-shadow:0 12px 26px rgba(79,70,229,.28)}\n"
".logo svg{width:42px;height:42px}\n"
".dev{font-size:19px;font-weight:700;letter-spacing:.5px}\n"
".sub{font-size:13px;color:var(--mute)}\n"
".card{background:var(--card);border-radius:18px;box-shadow:0 14px 40px rgba(30,41,59,.10);padding:22px 20px 24px}\n"
".title{font-size:17px;font-weight:700;margin:0 0 4px}\n"
".hint{font-size:12.5px;color:var(--mute);line-height:1.6;margin:0 0 16px}\n"
".field{margin-bottom:15px}\n"
".label{display:block;font-size:13px;font-weight:600;color:#334155;margin-bottom:7px}\n"
".inputrow{position:relative;display:flex;align-items:center}\n"
"input[type=text],input[type=password],input[type=number]{width:100%;height:48px;border:1.5px solid var(--line);border-radius:12px;padding:0 14px;font-size:15px;color:var(--ink);background:#f8fafc;outline:none;transition:border-color .15s,background .15s}\n"
"input:focus{border-color:var(--pri);background:#fff}\n"
"input::placeholder{color:#94a3b8}\n"
".eye{position:absolute;right:8px;height:36px;width:44px;border:0;background:transparent;color:var(--mute);font-size:13px;cursor:pointer;border-radius:8px}\n"
".eye:active{background:#eef2ff}\n"
".toggle{display:flex;align-items:center;gap:10px;padding:12px 14px;border:1.5px solid var(--line);border-radius:12px;background:#f8fafc;margin-bottom:15px;cursor:pointer;user-select:none}\n"
".toggle input{width:20px;height:20px;accent-color:var(--pri)}\n"
".toggle .t1{font-size:14px;font-weight:600}\n"
".toggle .t2{font-size:12px;color:var(--mute)}\n"
".toggle.disabled{opacity:.5;pointer-events:none}\n"
".btn{width:100%;height:50px;border:0;border-radius:13px;font-size:16px;font-weight:700;cursor:pointer;transition:transform .08s,box-shadow .15s}\n"
".btn:active{transform:scale(.985)}\n"
".btn-primary{color:#fff;background:linear-gradient(135deg,var(--pri),var(--pri2));box-shadow:0 10px 22px rgba(79,70,229,.30)}\n"
".btn-primary[disabled]{opacity:.6;box-shadow:none}\n"
".btn-ghost{margin-top:11px;background:#fff;color:var(--mute);border:1.5px solid var(--line);font-size:15px;font-weight:600}\n"
".feedback{display:none;margin-top:15px;padding:12px 14px;border-radius:12px;font-size:13.5px;line-height:1.55;word-break:break-word}\n"
".feedback.show{display:block}\n"
".feedback.ok{background:#ecfdf5;color:var(--ok);border:1px solid #a7f3d0}\n"
".feedback.err{background:#fef2f2;color:var(--err);border:1px solid #fecaca}\n"
".feedback.warn{background:#fffbeb;color:var(--warn);border:1px solid #fde68a}\n"
".steps{margin:18px 0 0;padding:14px 16px;background:#f8fafc;border-radius:13px;border:1px dashed var(--line)}\n"
".steps h4{margin:0 0 8px;font-size:12.5px;color:var(--mute);font-weight:700;letter-spacing:.4px}\n"
".steps ol{margin:0;padding-left:18px;color:#475569;font-size:12.5px;line-height:1.8}\n"
".lastresult{margin:0 0 14px;font-size:12.5px;color:var(--mute)}\n"
".foot{text-align:center;color:#94a3b8;font-size:11.5px;margin-top:18px}\n"
"</style>\n"
"</head>\n"
"<body>\n"
"<div class='wrap'>\n"
"  <div class='brand'>\n"
"    <div class='logo'>\n"
"      <svg viewBox='0 0 24 24' fill='none' xmlns='http://www.w3.org/2000/svg'>\n"
"        <rect x='4' y='9.5' width='16' height='11' rx='2.6' stroke='#fff' stroke-width='1.7' fill='rgba(255,255,255,0.15)'/>\n"
"        <path d='M8 9.5V7.2a4 4 0 0 1 8 0v2.3' stroke='#fff' stroke-width='1.7' stroke-linecap='round'/>\n"
"        <circle cx='12' cy='14' r='1.7' fill='#fff'/>\n"
"        <rect x='11.2' y='15' width='1.6' height='3' rx='0.8' fill='#fff'/>\n"
"      </svg>\n"
"    </div>\n"
"    <div class='dev'>智能门锁</div>\n"
"    <div class='sub'>SmartLock · 网络配网</div>\n"
"  </div>\n"
"  <div class='card'>\n"
"    <h2 class='title'>网络配置</h2>\n"
"    <p class='hint'>请先连接设备热点 <b>{{AP_SSID}}</b>，然后填写门锁要连接的 2.4 GHz WiFi 与网关地址。</p>\n"
"    <p class='lastresult' id='lastResult' data-text='{{LAST_RESULT}}'></p>\n"
"    <div class='toggle disabled' id='keepToggle'>\n"
"      <input type='checkbox' id='keepMode'>\n"
"      <div><div class='t1'>保留原 WiFi，只修改网关</div><div class='t2' id='keepTip'>需要已有网络配置</div></div>\n"
"    </div>\n"
"    <div class='field' id='ssidField'>\n"
"      <label class='label' for='ssid'>WiFi 名称 (SSID)</label>\n"
"      <input type='text' id='ssid' placeholder='例如 Home-2.4G' autocomplete='off' autocapitalize='off'>\n"
"    </div>\n"
"    <div class='field' id='pwField'>\n"
"      <label class='label' for='password'>WiFi 密码</label>\n"
"      <div class='inputrow'>\n"
"        <input type='password' id='password' placeholder='8~63 位 WPA2 密码' autocomplete='off'>\n"
"        <button class='eye' type='button' id='eyeBtn'>显示</button>\n"
"      </div>\n"
"    </div>\n"
"    <div class='field'>\n"
"      <label class='label' for='host'>网关地址 (IPv4)</label>\n"
"      <input type='text' id='host' placeholder='例如 192.168.1.100' inputmode='decimal' autocomplete='off'>\n"
"    </div>\n"
"    <div class='field'>\n"
"      <label class='label' for='port'>网关端口</label>\n"
"      <input type='number' id='port' value='4001' min='1' max='65535' inputmode='numeric'>\n"
"    </div>\n"
"    <button class='btn btn-primary' id='saveBtn'>保存并连接</button>\n"
"    <button class='btn btn-ghost' id='cancelBtn'>取消配网</button>\n"
"    <div class='feedback' id='feedback'></div>\n"
"    <div class='steps'>\n"
"      <h4>配网步骤</h4>\n"
"      <ol>\n"
"        <li>连接设备热点 <b>{{AP_SSID}}</b>（无外网属正常，请保持连接）。</li>\n"
"        <li>填写 WiFi 名称、密码与电脑网关的 IPv4 和端口。</li>\n"
"        <li>点击“保存并连接”，热点将短暂断开进行试连。</li>\n"
"        <li>若 D1 重新快闪，请重连热点修改后重试。</li>\n"
"      </ol>\n"
"    </div>\n"
"  </div>\n"
"  <div class='foot'>仅用于本机限时配网 · 不会开锁或读取凭据</div>\n"
"</div>\n"
"<script>\n"
"(function(){\n"
"  var TOKEN='{{TOKEN}}';\n"
"  var HAS_CONFIG=({{HAS_CONFIG}}===1);\n"
"  var keepToggle=document.getElementById('keepToggle');\n"
"  var keepMode=document.getElementById('keepMode');\n"
"  var ssidField=document.getElementById('ssidField');\n"
"  var pwField=document.getElementById('pwField');\n"
"  var fb=document.getElementById('feedback');\n"
"  function showFeedback(kind,msg){fb.className='feedback show '+kind;fb.textContent=msg;}\n"
"  function hideFeedback(){fb.className='feedback';fb.textContent='';}\n"
"  var lr=document.getElementById('lastResult');\n"
"  var lrt=lr.getAttribute('data-text');\n"
"  if(lrt&&lrt.length>0){lr.textContent=lrt;}else{lr.style.display='none';}\n"
"  if(HAS_CONFIG){keepToggle.className='toggle';document.getElementById('keepTip').textContent='仅更新网关地址与端口';}\n"
"  function applyKeep(){\n"
"    var keep=HAS_CONFIG&&keepMode.checked;\n"
"    ssidField.style.display=keep?'none':'block';\n"
"    pwField.style.display=keep?'none':'block';\n"
"  }\n"
"  keepMode.addEventListener('change',applyKeep);\n"
"  applyKeep();\n"
"  document.getElementById('eyeBtn').addEventListener('click',function(){\n"
"    var pw=document.getElementById('password');\n"
"    var b=this;\n"
"    if(pw.type==='password'){pw.type='text';b.textContent='隐藏';}else{pw.type='password';b.textContent='显示';}\n"
"  });\n"
"  function validIPv4(s){\n"
"    var m=s.match(/^(\\d{1,3})\\.(\\d{1,3})\\.(\\d{1,3})\\.(\\d{1,3})$/);\n"
"    if(!m){return false;}\n"
"    for(var i=1;i<=4;i++){var v=parseInt(m[i],10);if(v<0||v>255){return false;}if(m[i].length>1&&m[i][0]==='0'){return false;}}\n"
"    return true;\n"
"  }\n"
"  function submitConfigure(){\n"
"    hideFeedback();\n"
"    var keep=HAS_CONFIG&&keepMode.checked;\n"
"    var mode=keep?'keep':'replace';\n"
"    var host=document.getElementById('host').value.trim();\n"
"    var port=document.getElementById('port').value.trim();\n"
"    var ssid=document.getElementById('ssid').value;\n"
"    var pw=document.getElementById('password').value;\n"
"    if(!validIPv4(host)){showFeedback('err','请填写正确的网关 IPv4 地址');return;}\n"
"    var pn=parseInt(port,10);\n"
"    if(!(pn>=1&&pn<=65535)){showFeedback('err','端口需为 1~65535');return;}\n"
"    if(mode==='replace'){\n"
"      var sl=0;try{sl=unescape(encodeURIComponent(ssid)).length;}catch(e){sl=ssid.length;}\n"
"      if(sl<1||sl>32){showFeedback('err','WiFi 名称需为 1~32 字节');return;}\n"
"      if(pw.length<8||pw.length>63){showFeedback('err','WiFi 密码需为 8~63 位');return;}\n"
"    }\n"
"    var p=new URLSearchParams();\n"
"    p.set('token',TOKEN);p.set('mode',mode);p.set('host',host);p.set('port',String(pn));\n"
"    if(mode==='replace'){p.set('ssid',ssid);p.set('password',pw);}\n"
"    var btn=document.getElementById('saveBtn');btn.disabled=true;\n"
"    fetch('/configure',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:p.toString()})\n"
"      .then(function(r){return r.text().then(function(t){return {s:r.status,t:t};});})\n"
"      .then(function(o){btn.disabled=false;handleSubmit(o.s);})\n"
"      .catch(function(){btn.disabled=false;showFeedback('err','网络中断，请重试');});\n"
"  }\n"
"  function handleSubmit(code){\n"
"    if(code===202){showFeedback('ok','已收到，正在试连，热点将断开。D1 重新快闪表示需重连修改。');}\n"
"    else if(code===400){showFeedback('err','表单校验失败，请检查填写内容。');}\n"
"    else if(code===403){showFeedback('err','配网窗口或令牌已失效，请重新长按 KEY3 开启配网。');}\n"
"    else if(code===409){showFeedback('warn','设备忙或没有可用的旧网络配置。');}\n"
"    else if(code===413){showFeedback('err','请求内容过大。');}\n"
"    else{showFeedback('err','提交失败（'+code+'），请重试。');}\n"
"  }\n"
"  function submitCancel(){\n"
"    hideFeedback();\n"
"    var p=new URLSearchParams();p.set('token',TOKEN);\n"
"    fetch('/cancel',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:p.toString()})\n"
"      .then(function(r){return r.text().then(function(t){return {s:r.status,t:t};});})\n"
"      .then(function(o){if(o.s===200){showFeedback('ok','已取消配网，热点即将关闭。');}else if(o.s===403){showFeedback('err','令牌已失效。');}else{showFeedback('err','取消失败（'+o.s+'）。');}})\n"
"      .catch(function(){showFeedback('err','网络中断，请重试');});\n"
"  }\n"
"  document.getElementById('saveBtn').addEventListener('click',submitConfigure);\n"
"  document.getElementById('cancelBtn').addEventListener('click',submitCancel);\n"
"})();\n"
"</script>\n"
"</body>\n"
"</html>\n";

static size_t wshp_page_name_eq(const char *s, size_t len, const char *name)
{
    size_t i;
    if (len != strlen(name))
    {
        return 0u;
    }
    for (i = 0u; i < len; i++)
    {
        if (s[i] != name[i])
        {
            return 0u;
        }
    }
    return 1u;
}

/* 渲染模板：替换 {{TOKEN}}/{{AP_SSID}}/{{HAS_CONFIG}}/{{LAST_RESULT}}。返回写入长度，溢出返回 0。 */
static size_t wifi_setup_page_render(char *dst, size_t cap, const char *token, const char *ap_ssid,
                                     int has_config, const char *last_result)
{
    const char *p = wifi_setup_page_html;
    size_t pos = 0u;

    if ((dst == NULL) || (cap == 0u))
    {
        return 0u;
    }
    while (*p != '\0')
    {
        if ((p[0] == '{') && (p[1] == '{'))
        {
            const char *end = strstr(p, "}}");
            if (end != NULL)
            {
                const char *name = p + 2;
                size_t nlen = (size_t)(end - name);
                const char *val = NULL;
                char has_buf[2];
                if (wshp_page_name_eq(name, nlen, "TOKEN") != 0u)
                {
                    val = (token != NULL) ? token : "";
                }
                else if (wshp_page_name_eq(name, nlen, "AP_SSID") != 0u)
                {
                    val = (ap_ssid != NULL) ? ap_ssid : "";
                }
                else if (wshp_page_name_eq(name, nlen, "HAS_CONFIG") != 0u)
                {
                    has_buf[0] = (has_config != 0) ? '1' : '0';
                    has_buf[1] = '\0';
                    val = has_buf;
                }
                else if (wshp_page_name_eq(name, nlen, "LAST_RESULT") != 0u)
                {
                    val = (last_result != NULL) ? last_result : "";
                }
                if (val != NULL)
                {
                    while (*val != '\0')
                    {
                        if ((pos + 1u) >= cap) { return 0u; }
                        dst[pos++] = *val++;
                    }
                    p = end + 2;
                    continue;
                }
            }
        }
        if ((pos + 1u) >= cap)
        {
            return 0u;
        }
        dst[pos++] = *p++;
    }
    dst[pos] = '\0';
    return pos;
}

#endif /* WIFI_SETUP_PAGE_H */
