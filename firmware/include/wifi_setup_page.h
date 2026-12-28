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
 * 【新增表单字段 / 提交命令扩展方法（批量添加）】当前表单字段：ssid、password、host、port、
 *   keepMode（→mode=keep/replace）。新增字段时按以下位置一并修改，保持“页面—解析—存储”一致：
 *     1) 本文件 HTML 模板内新增 <input>/<label>（沿用现有 .field/.label 样式类）；
 *     2) JS 提交处（p.set('mode'/'host'/'port'/'ssid'/'password')）同步 append 新字段；
 *     3) wifi_setup_http.c 的字段解析（form_get）与 wifi_setup.c 的 pending_* 字段；
 *     4) 若字段需持久化 → 按 wifi_setup_store.h 顶部的记录扩展方法写入 24C02；
 *     5) 同步 docs/04 附录 wifi-setup-draft 的请求字段说明。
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
"<title>\346\231\272\350\203\275\351\227\250\351\224\201 \302\267 \347\275\221\347\273\234\351\205\215\347\275\256</title>\n"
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
"    <div class='dev'>\346\231\272\350\203\275\351\227\250\351\224\201</div>\n"
"    <div class='sub'>SmartLock \302\267 \347\275\221\347\273\234\351\205\215\347\275\221</div>\n"
"  </div>\n"
"  <div class='card'>\n"
"    <h2 class='title'>\347\275\221\347\273\234\351\205\215\347\275\256</h2>\n"
"    <p class='hint'>\350\257\267\345\205\210\350\277\236\346\216\245\350\256\276\345\244\207\347\203\255\347\202\271 <b>{{AP_SSID}}</b>\357\274\214\347\204\266\345\220\216\345\241\253\345\206\231\351\227\250\351\224\201\350\246\201\350\277\236\346\216\245\347\232\204 2.4 GHz WiFi \344\270\216\347\275\221\345\205\263\345\234\260\345\235\200\343\200\202</p>\n"
"    <p class='lastresult' id='lastResult' data-text='{{LAST_RESULT}}'></p>\n"
"    <div class='toggle disabled' id='keepToggle'>\n"
"      <input type='checkbox' id='keepMode'>\n"
"      <div><div class='t1'>\344\277\235\347\225\231\345\216\237 WiFi\357\274\214\345\217\252\344\277\256\346\224\271\347\275\221\345\205\263</div><div class='t2' id='keepTip'>\351\234\200\350\246\201\345\267\262\346\234\211\347\275\221\347\273\234\351\205\215\347\275\256</div></div>\n"
"    </div>\n"
"    <div class='field' id='ssidField'>\n"
"      <label class='label' for='ssid'>WiFi \345\220\215\347\247\260 (SSID)</label>\n"
"      <input type='text' id='ssid' placeholder='\344\276\213\345\246\202 Home-2.4G' autocomplete='off' autocapitalize='off'>\n"
"    </div>\n"
"    <div class='field' id='pwField'>\n"
"      <label class='label' for='password'>WiFi \345\257\206\347\240\201</label>\n"
"      <div class='inputrow'>\n"
"        <input type='password' id='password' placeholder='8~63 \344\275\215 WPA2 \345\257\206\347\240\201' autocomplete='off'>\n"
"        <button class='eye' type='button' id='eyeBtn'>\346\230\276\347\244\272</button>\n"
"      </div>\n"
"    </div>\n"
"    <div class='field'>\n"
"      <label class='label' for='host'>\347\275\221\345\205\263\345\234\260\345\235\200 (IPv4)</label>\n"
"      <input type='text' id='host' placeholder='\344\276\213\345\246\202 192.168.1.100' inputmode='decimal' autocomplete='off'>\n"
"    </div>\n"
"    <div class='field'>\n"
"      <label class='label' for='port'>\347\275\221\345\205\263\347\253\257\345\217\243</label>\n"
"      <input type='number' id='port' value='4001' min='1' max='65535' inputmode='numeric'>\n"
"    </div>\n"
"    <button class='btn btn-primary' id='saveBtn'>\344\277\235\345\255\230\345\271\266\350\277\236\346\216\245</button>\n"
"    <button class='btn btn-ghost' id='cancelBtn'>\345\217\226\346\266\210\351\205\215\347\275\221</button>\n"
"    <div class='feedback' id='feedback'></div>\n"
"    <div class='steps'>\n"
"      <h4>\351\205\215\347\275\221\346\255\245\351\252\244</h4>\n"
"      <ol>\n"
"        <li>\350\277\236\346\216\245\350\256\276\345\244\207\347\203\255\347\202\271 <b>{{AP_SSID}}</b>\357\274\210\346\227\240\345\244\226\347\275\221\345\261\236\346\255\243\345\270\270\357\274\214\350\257\267\344\277\235\346\214\201\350\277\236\346\216\245\357\274\211\343\200\202</li>\n"
"        <li>\345\241\253\345\206\231 WiFi \345\220\215\347\247\260\343\200\201\345\257\206\347\240\201\344\270\216\347\224\265\350\204\221\347\275\221\345\205\263\347\232\204 IPv4 \345\222\214\347\253\257\345\217\243\343\200\202</li>\n"
"        <li>\347\202\271\345\207\273\342\200\234\344\277\235\345\255\230\345\271\266\350\277\236\346\216\245\342\200\235\357\274\214\347\203\255\347\202\271\345\260\206\347\237\255\346\232\202\346\226\255\345\274\200\350\277\233\350\241\214\350\257\225\350\277\236\343\200\202</li>\n"
"        <li>\350\213\245 D1 \351\207\215\346\226\260\345\277\253\351\227\252\357\274\214\350\257\267\351\207\215\350\277\236\347\203\255\347\202\271\344\277\256\346\224\271\345\220\216\351\207\215\350\257\225\343\200\202</li>\n"
"      </ol>\n"
"    </div>\n"
"  </div>\n"
"  <div class='foot'>\344\273\205\347\224\250\344\272\216\346\234\254\346\234\272\351\231\220\346\227\266\351\205\215\347\275\221 \302\267 \344\270\215\344\274\232\345\274\200\351\224\201\346\210\226\350\257\273\345\217\226\345\207\255\346\215\256</div>\n"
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
"  if(HAS_CONFIG){keepToggle.className='toggle';document.getElementById('keepTip').textContent='\344\273\205\346\233\264\346\226\260\347\275\221\345\205\263\345\234\260\345\235\200\344\270\216\347\253\257\345\217\243';}\n"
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
"    if(pw.type==='password'){pw.type='text';b.textContent='\351\232\220\350\227\217';}else{pw.type='password';b.textContent='\346\230\276\347\244\272';}\n"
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
"    if(!validIPv4(host)){showFeedback('err','\350\257\267\345\241\253\345\206\231\346\255\243\347\241\256\347\232\204\347\275\221\345\205\263 IPv4 \345\234\260\345\235\200');return;}\n"
"    var pn=parseInt(port,10);\n"
"    if(!(pn>=1&&pn<=65535)){showFeedback('err','\347\253\257\345\217\243\351\234\200\344\270\272 1~65535');return;}\n"
"    if(mode==='replace'){\n"
"      var sl=0;try{sl=unescape(encodeURIComponent(ssid)).length;}catch(e){sl=ssid.length;}\n"
"      if(sl<1||sl>32){showFeedback('err','WiFi \345\220\215\347\247\260\351\234\200\344\270\272 1~32 \345\255\227\350\212\202');return;}\n"
"      if(pw.length<8||pw.length>63){showFeedback('err','WiFi \345\257\206\347\240\201\351\234\200\344\270\272 8~63 \344\275\215');return;}\n"
"    }\n"
"    var p=new URLSearchParams();\n"
"    p.set('token',TOKEN);p.set('mode',mode);p.set('host',host);p.set('port',String(pn));\n"
"    if(mode==='replace'){p.set('ssid',ssid);p.set('password',pw);}\n"
"    var btn=document.getElementById('saveBtn');btn.disabled=true;\n"
"    fetch('/configure',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:p.toString()})\n"
"      .then(function(r){return r.text().then(function(t){return {s:r.status,t:t};});})\n"
"      .then(function(o){btn.disabled=false;handleSubmit(o.s);})\n"
"      .catch(function(){btn.disabled=false;showFeedback('err','\347\275\221\347\273\234\344\270\255\346\226\255\357\274\214\350\257\267\351\207\215\350\257\225');});\n"
"  }\n"
"  function handleSubmit(code){\n"
"    if(code===202){showFeedback('ok','\345\267\262\346\224\266\345\210\260\357\274\214\346\255\243\345\234\250\350\257\225\350\277\236\357\274\214\347\203\255\347\202\271\345\260\206\346\226\255\345\274\200\343\200\202D1 \351\207\215\346\226\260\345\277\253\351\227\252\350\241\250\347\244\272\351\234\200\351\207\215\350\277\236\344\277\256\346\224\271\343\200\202');}\n"
"    else if(code===400){showFeedback('err','\350\241\250\345\215\225\346\240\241\351\252\214\345\244\261\350\264\245\357\274\214\350\257\267\346\243\200\346\237\245\345\241\253\345\206\231\345\206\205\345\256\271\343\200\202');}\n"
"    else if(code===403){showFeedback('err','\351\205\215\347\275\221\347\252\227\345\217\243\346\210\226\344\273\244\347\211\214\345\267\262\345\244\261\346\225\210\357\274\214\350\257\267\351\207\215\346\226\260\351\225\277\346\214\211 KEY3 \345\274\200\345\220\257\351\205\215\347\275\221\343\200\202');}\n"
"    else if(code===409){showFeedback('warn','\350\256\276\345\244\207\345\277\231\346\210\226\346\262\241\346\234\211\345\217\257\347\224\250\347\232\204\346\227\247\347\275\221\347\273\234\351\205\215\347\275\256\343\200\202');}\n"
"    else if(code===413){showFeedback('err','\350\257\267\346\261\202\345\206\205\345\256\271\350\277\207\345\244\247\343\200\202');}\n"
"    else{showFeedback('err','\346\217\220\344\272\244\345\244\261\350\264\245\357\274\210'+code+'\357\274\211\357\274\214\350\257\267\351\207\215\350\257\225\343\200\202');}\n"
"  }\n"
"  function submitCancel(){\n"
"    hideFeedback();\n"
"    var p=new URLSearchParams();p.set('token',TOKEN);\n"
"    fetch('/cancel',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:p.toString()})\n"
"      .then(function(r){return r.text().then(function(t){return {s:r.status,t:t};});})\n"
"      .then(function(o){if(o.s===200){showFeedback('ok','\345\267\262\345\217\226\346\266\210\351\205\215\347\275\221\357\274\214\347\203\255\347\202\271\345\215\263\345\260\206\345\205\263\351\227\255\343\200\202');}else if(o.s===403){showFeedback('err','\344\273\244\347\211\214\345\267\262\345\244\261\346\225\210\343\200\202');}else{showFeedback('err','\345\217\226\346\266\210\345\244\261\350\264\245\357\274\210'+o.s+'\357\274\211\343\200\202');}})\n"
"      .catch(function(){showFeedback('err','\347\275\221\347\273\234\344\270\255\346\226\255\357\274\214\350\257\267\351\207\215\350\257\225');});\n"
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

/*
 * 流式渲染核心：把模板+占位值视作一条虚拟字节流，只把 [offset, offset+cap) 片段写入 dst。
 *   - dst==NULL / cap==0：只测量总长度，返回虚拟流总字节数。
 *   - 否则返回实际写入 dst 的字节数（不足 cap 时为剩余长度）。
 * 端点状态：占位值内可任意切分（每块独立调用即从任意偏移续发），无需整页缓冲。
 */
typedef struct
{
    char  *dst;
    size_t cap;
    size_t offset;
    size_t vpos;
    size_t written;
} wshp_sink_t;

static void wshp_sink_put(wshp_sink_t *sk, const char *s, size_t len)
{
    size_t i;
    for (i = 0u; i < len; i++)
    {
        size_t p = sk->vpos;
        sk->vpos++;
        if ((sk->dst != NULL) && (p >= sk->offset))
        {
            size_t at = p - sk->offset;
            if (at < sk->cap)
            {
                sk->dst[at] = s[i];
                if ((at + 1u) > sk->written)
                {
                    sk->written = at + 1u;
                }
            }
        }
    }
}

static size_t wshp_render_core(wshp_sink_t *sk, const char *token, const char *ap_ssid,
                               int has_config, const char *last_result)
{
    const char *p = wifi_setup_page_html;
    char has_buf[2];

    has_buf[0] = (has_config != 0) ? '1' : '0';
    has_buf[1] = '\0';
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
                    val = has_buf;
                }
                else if (wshp_page_name_eq(name, nlen, "LAST_RESULT") != 0u)
                {
                    val = (last_result != NULL) ? last_result : "";
                }
                if (val != NULL)
                {
                    wshp_sink_put(sk, val, strlen(val));
                    p = end + 2;
                    continue;
                }
            }
        }
        wshp_sink_put(sk, p, 1u);
        p++;
    }
    return sk->vpos;
}

/* 页面渲染后的总字节数（用于 Content-Length；不写任何缓冲）。 */
static size_t wifi_setup_page_length(const char *token, const char *ap_ssid,
                                     int has_config, const char *last_result)
{
    wshp_sink_t sk;
    sk.dst = NULL;
    sk.cap = 0u;
    sk.offset = 0u;
    sk.vpos = 0u;
    sk.written = 0u;
    return wshp_render_core(&sk, token, ap_ssid, has_config, last_result);
}

/* 从 offset 起渲染至多 cap 字节到 dst，返回写入字节数（0 表示越界/无内容）。 */
static size_t wifi_setup_page_render_range(char *dst, size_t cap, size_t offset,
                                           const char *token, const char *ap_ssid,
                                           int has_config, const char *last_result)
{
    wshp_sink_t sk;
    if ((dst == NULL) || (cap == 0u))
    {
        return 0u;
    }
    sk.dst = dst;
    sk.cap = cap;
    sk.offset = offset;
    sk.vpos = 0u;
    sk.written = 0u;
    (void)wshp_render_core(&sk, token, ap_ssid, has_config, last_result);
    return sk.written;
}

#ifndef WIFI_SETUP_PAGE_STREAM_ONLY
/* 整页一次性渲染（仅主机测试/预览生成使用；固件侧只用 length+render_range 流式发送）。 */
static size_t wifi_setup_page_render(char *dst, size_t cap, const char *token, const char *ap_ssid,
                                     int has_config, const char *last_result)
{
    size_t total;
    size_t n;

    if ((dst == NULL) || (cap == 0u))
    {
        return 0u;
    }
    total = wifi_setup_page_length(token, ap_ssid, has_config, last_result);
    if ((total + 1u) > cap)
    {
        return 0u;
    }
    n = wifi_setup_page_render_range(dst, total, 0u, token, ap_ssid, has_config, last_result);
    if (n != total)
    {
        return 0u;
    }
    dst[n] = '\0';
    return n;
}
#endif /* WIFI_SETUP_PAGE_STREAM_ONLY */

#endif /* WIFI_SETUP_PAGE_H */
