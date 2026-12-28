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
"<!doctype html>\n"
"<html lang='zh-CN'>\n"
"<head>\n"
"<meta charset='utf-8'>\n"
"<meta name='viewport' content='width=device-width,initial-scale=1,viewport-fit=cover'>\n"
"<title>\350\277\236\346\216\245\351\227\250\351\224\201 \302\267 \351\227\250\345\272\217 MONO</title>\n"
"<style>\n"
":root{--paper:#f5f5f2;--ink:#202220;--sub:#4a4c4a;--line:#cfcdc6;--field:#fff;--err:#a8352c;--ok:#1f6b57;--signal:#f56832}\n"
"@media(prefers-color-scheme:dark){\n"
":root{color-scheme:dark;--paper:#151818;--ink:#f1f3ef;--sub:#b3bfbb;--line:#596664;--field:#1d2323;--err:#ff9991;--ok:#83dfba;--signal:#ff935d}}\n"
"*{box-sizing:border-box}[hidden]{display:none!important}\n"
"body{margin:0;background:var(--paper);color:var(--ink);font:15px/1.55 -apple-system,BlinkMacSystemFont,'PingFang SC','Microsoft YaHei',sans-serif}\n"
"main{max-width:520px;margin:auto;padding:24px 20px calc(28px + env(safe-area-inset-bottom,0px))}\n"
"header,.row,.actions,.toggle{display:flex;align-items:center;gap:10px}\n"
"header{font-size:16px;font-weight:650;gap:7px}\n"
"header span{font-size:12px;letter-spacing:.21em;font-weight:500}\n"
"header small{margin-left:auto;color:var(--sub);font-size:13px;font-weight:400}\n"
"h1{font-size:28px;margin:24px 0 4px;line-height:1.3}\n"
"p,summary{font-size:14px;color:var(--sub);margin:4px 0 0;overflow-wrap:anywhere}\n"
"b{font-family:ui-monospace,Consolas,monospace;color:var(--ink)}\n"
"section{margin-top:20px;padding-top:17px;border-top:1px solid var(--line)}\n"
"h2{margin:0;font-size:16px;font-weight:600}\n"
"h2 span{font:13px ui-monospace,monospace;margin-right:10px;color:var(--sub)}\n"
"label{display:block;font-size:14px;margin:12px 0 5px;color:var(--sub)}\n"
".toggle{min-height:44px;margin:4px 0;color:var(--ink);cursor:pointer}\n"
"input[type=checkbox]{width:19px;height:19px;accent-color:var(--ink);margin:0}\n"
"input:not([type=checkbox]),button{height:46px;min-width:0;border:1px solid var(--line);border-radius:7px;font:inherit}\n"
"input:not([type=checkbox]){width:100%;font-size:16px;padding:0 12px;background:var(--field);color:var(--ink)}\n"
"input::placeholder{color:var(--sub)}\n"
"input[aria-invalid=true]{border-color:var(--err)}\n"
":focus-visible{outline:2px solid var(--signal);outline-offset:2px}\n"
"button{background:none;color:inherit;cursor:pointer;padding:0 14px}\n"
"button:disabled{opacity:.55}\n"
".pw{position:relative}\n"
"#password{padding-right:62px}\n"
"#eyeBtn{position:absolute;right:1px;top:1px;height:44px;border:0;font-size:14px}\n"
".row{display:grid;grid-template-columns:minmax(0,1fr) 28%;align-items:start}\n"
".actions{margin-top:22px}\n"
"#saveBtn{flex:1;background:var(--ink);color:var(--paper);border-color:var(--ink);font-weight:600}\n"
"#feedback:not(:empty),#lastResult:not(:empty){margin-top:14px;border-left:2px solid var(--signal);padding:3px 10px;color:var(--ink)}\n"
"#feedback.err:not(:empty),.error{color:var(--err);border-color:var(--err)}\n"
"#feedback.ok:not(:empty){color:var(--ok);border-color:var(--ok)}\n"
".error{font-size:13px}\n"
"details{border-top:1px solid var(--line);margin-top:20px}\n"
"summary{cursor:pointer;padding:12px 0}\n"
"@media(max-width:359px){.row{display:block}.actions{flex-wrap:wrap}main{padding-inline:16px}}\n"
"@media(min-width:700px){main{padding-top:6vh}}\n"
"</style>\n"
"</head>\n"
"<body>\n"
"<main>\n"
"<header><svg width='21' height='25' viewBox='0 0 24 28' fill='none' aria-hidden='true'>\n"
"<rect x='4.5' y='2' width='15' height='24' rx='3.6' stroke='currentColor' stroke-width='1.8'/>\n"
"<circle cx='12' cy='16.4' r='2.7' fill='#f56832'/></svg>\351\227\250\345\272\217 <span>MONO</span><small>\346\234\254\345\234\260\351\205\215\347\275\221</small></header>\n"
"<h1>\350\277\236\346\216\245\351\227\250\351\224\201</h1>\n"
"<p>\350\257\267\344\277\235\346\214\201\350\277\236\346\216\245\347\203\255\347\202\271 <b>{{AP_SSID}}</b>\343\200\202\346\211\213\346\234\272\346\217\220\347\244\272\346\227\240\344\272\222\350\201\224\347\275\221\346\227\266\357\274\214\351\200\211\346\213\251\347\273\247\347\273\255\350\277\236\346\216\245\343\200\202</p>\n"
"<p id='lastResult' role='status'>{{LAST_RESULT}}</p>\n"
"<section>\n"
"<h2><span>01</span>\346\227\240\347\272\277\347\275\221\347\273\234</h2>\n"
"<label class='toggle' id='keepToggle' hidden><input type='checkbox' id='keepMode'>\344\277\235\347\225\231\345\216\237 Wi-Fi\357\274\214\345\217\252\344\277\256\346\224\271\347\275\221\345\205\263</label>\n"
"<div id='network'>\n"
"<label for='ssid'>Wi-Fi \345\220\215\347\247\260 \302\267 2.4 GHz</label>\n"
"<input type='text' id='ssid' placeholder='\350\276\223\345\205\245\351\227\250\351\224\201\350\246\201\350\277\236\346\216\245\347\232\204\347\275\221\347\273\234\345\220\215\347\247\260' autocomplete='off' autocapitalize='off' spellcheck='false'>\n"
"<label for='password'>Wi-Fi \345\257\206\347\240\201</label>\n"
"<div class='pw'><input type='password' id='password' placeholder='8\357\275\23663 \344\270\252\345\255\227\347\254\246' autocomplete='off' autocapitalize='off' spellcheck='false'>\n"
"<button type='button' id='eyeBtn' aria-label='\346\230\276\347\244\272 Wi-Fi \345\257\206\347\240\201' aria-pressed='false'>\346\230\276\347\244\272</button></div>\n"
"</div>\n"
"</section>\n"
"<section>\n"
"<h2><span>02</span>\347\224\265\350\204\221\347\275\221\345\205\263</h2>\n"
"<p>\345\241\253\345\206\231\350\277\220\350\241\214\347\275\221\345\205\263\347\232\204\347\224\265\350\204\221\345\234\250\345\261\200\345\237\237\347\275\221\344\270\255\347\232\204\345\234\260\345\235\200\343\200\202</p>\n"
"<div class='row'>\n"
"<div><label for='host'>IPv4 \345\234\260\345\235\200</label><input type='text' id='host' placeholder='192.168.1.100' autocomplete='off' spellcheck='false'></div>\n"
"<div><label for='port'>\347\253\257\345\217\243</label><input type='text' id='port' value='4001' inputmode='numeric' maxlength='5'></div>\n"
"</div>\n"
"</section>\n"
"<div class='actions'><button id='saveBtn'>\344\277\235\345\255\230\345\271\266\350\277\236\346\216\245</button><button id='cancelBtn'>\345\217\226\346\266\210\351\205\215\347\275\221</button></div>\n"
"<p id='feedback' role='status' aria-live='polite'></p>\n"
"<details><summary>\344\277\235\345\255\230\345\220\216\347\203\255\347\202\271\346\226\255\345\274\200\357\274\214\346\200\216\344\271\210\345\212\236\357\274\237</summary>\n"
"<p>\351\227\250\351\224\201\344\274\232\345\205\263\351\227\255\347\203\255\347\202\271\345\271\266\345\260\235\350\257\225\350\277\236\346\216\245\343\200\202\350\213\245 D1 \346\214\207\347\244\272\347\201\257\351\207\215\346\226\260\345\277\253\351\227\252\357\274\214\350\257\267\351\207\215\346\226\260\350\277\236\346\216\245\350\256\276\345\244\207\347\203\255\347\202\271\357\274\214\346\214\211\344\270\212\346\254\241\347\273\223\346\236\234\344\277\256\346\224\271\351\205\215\347\275\256\343\200\202</p></details>\n"
"</main>\n"
"<script>\n"
"(function(){\n"
"  var TOKEN='{{TOKEN}}', HAS_CONFIG=({{HAS_CONFIG}}===1);\n"
"  function get(id){return document.getElementById(id);}\n"
"  var keep=get('keepMode'),pw=get('password'),eye=get('eyeBtn'),fb=get('feedback');\n"
"  var save=get('saveBtn'),cancel=get('cancelBtn');\n"
"  get('keepToggle').hidden=!HAS_CONFIG;\n"
"  function reveal(on){\n"
"    pw.type=on?'text':'password';\n"
"    eye.textContent=on?'\351\232\220\350\227\217':'\346\230\276\347\244\272';\n"
"    eye.setAttribute('aria-pressed',String(on));\n"
"    eye.setAttribute('aria-label',eye.textContent+' Wi-Fi \345\257\206\347\240\201');\n"
"  }\n"
"  function clearError(){\n"
"    var e=get('fieldError');\n"
"    if(e){e.remove();}\n"
"    var input=document.querySelector('[aria-invalid]');\n"
"    if(input){input.removeAttribute('aria-invalid');input.removeAttribute('aria-describedby');}\n"
"  }\n"
"  function invalid(input,msg){\n"
"    var e=document.createElement('div');\n"
"    e.id='fieldError';e.className='error';e.textContent=msg;e.setAttribute('role','alert');\n"
"    (input===pw?input.parentNode:input).insertAdjacentElement('afterend',e);\n"
"    input.setAttribute('aria-invalid','true');input.setAttribute('aria-describedby',e.id);input.focus();\n"
"  }\n"
"  function mode(){\n"
"    clearError();reveal(false);\n"
"    get('network').hidden=HAS_CONFIG&&keep.checked;\n"
"  }\n"
"  mode();\n"
"  keep.onchange=mode;\n"
"  eye.onclick=function(){reveal(pw.type==='password');};\n"
"  window.addEventListener('pagehide',function(){pw.value='';reveal(false);});\n"
"  function feedback(kind,msg){fb.className=kind;fb.textContent=msg;}\n"
"  function validIPv4(s){\n"
"    var parts=s.split('.');\n"
"    return parts.length===4&&parts.every(function(v){return /^(0|[1-9][0-9]{0,2})$/.test(v)&&Number(v)<=255;});\n"
"  }\n"
"  function busy(on){\n"
"    document.querySelectorAll('input,button').forEach(function(el){el.disabled=on;});\n"
"  }\n"
"  function submit(stop){\n"
"    if(save.disabled)return;\n"
"    clearError();feedback('','');\n"
"    var p=new URLSearchParams();p.set('token',TOKEN);\n"
"    if(!stop){\n"
"      var retain=HAS_CONFIG&&keep.checked,ssid=get('ssid'),host=get('host'),port=get('port');\n"
"      if(!retain){\n"
"        var n=new TextEncoder().encode(ssid.value).length;\n"
"        if(!n||n>32)return invalid(ssid,'\350\257\267\350\276\223\345\205\245 1\357\275\23632 \345\255\227\350\212\202\347\232\204\347\275\221\347\273\234\345\220\215\347\247\260');\n"
"        if(!/^[ -~]{8,63}$/.test(pw.value))return invalid(pw,'\350\257\267\350\276\223\345\205\245 8\357\275\23663 \344\270\252\345\215\212\350\247\222\350\213\261\346\226\207\343\200\201\346\225\260\345\255\227\343\200\201\347\251\272\346\240\274\346\210\226\347\254\246\345\217\267');\n"
"        p.set('ssid',ssid.value);p.set('password',pw.value);\n"
"      }\n"
"      if(!validIPv4(host.value.trim()))return invalid(host,'\350\257\267\345\241\253\345\206\231\345\256\214\346\225\264\347\232\204 IPv4 \345\234\260\345\235\200');\n"
"      if(!/^[0-9]+$/.test(port.value)||Number(port.value)<1||Number(port.value)>65535)return invalid(port,'\350\257\267\350\276\223\345\205\245 1\357\275\23665535');\n"
"      p.set('mode',retain?'keep':'replace');p.set('host',host.value.trim());p.set('port',String(Number(port.value)));\n"
"    }\n"
"    reveal(false);busy(true);feedback('',stop?'\346\255\243\345\234\250\345\217\226\346\266\210\342\200\246':'\346\255\243\345\234\250\346\217\220\344\272\244\351\205\215\347\275\256\342\200\246');\n"
"    fetch(stop?'/cancel':'/configure',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:p.toString()})\n"
"      .then(function(r){\n"
"        if(r.status===(stop?200:202)){\n"
"          pw.value='';\n"
"          feedback('ok',stop?'\345\267\262\345\217\226\346\266\210\351\205\215\347\275\221\357\274\214\347\203\255\347\202\271\345\215\263\345\260\206\345\205\263\351\227\255\343\200\202':'\345\267\262\346\224\266\345\210\260\351\205\215\347\275\256\357\274\214\351\227\250\351\224\201\346\255\243\345\234\250\350\257\225\350\277\236\343\200\202\347\203\255\347\202\271\345\260\206\346\226\255\345\274\200\357\274\214\350\213\245 D1 \351\207\215\346\226\260\345\277\253\351\227\252\357\274\214\350\257\267\351\207\215\350\277\236\347\203\255\347\202\271\346\237\245\347\234\213\347\273\223\346\236\234\343\200\202');\n"
"          return;\n"
"        }\n"
"        busy(false);\n"
"        var errors={400:'\350\257\267\346\243\200\346\237\245\347\275\221\347\273\234\345\220\215\347\247\260\343\200\201\345\257\206\347\240\201\345\222\214\347\275\221\345\205\263\345\234\260\345\235\200\343\200\202',403:'\351\205\215\347\275\221\347\252\227\345\217\243\345\267\262\345\244\261\346\225\210\357\274\214\350\257\267\351\225\277\346\214\211 KEY3 \351\207\215\346\226\260\345\274\200\345\220\257\343\200\202',409:'\350\256\276\345\244\207\345\277\231\346\210\226\346\262\241\346\234\211\345\217\257\347\224\250\347\232\204\346\227\247\347\275\221\347\273\234\351\205\215\347\275\256\343\200\202',413:'\346\217\220\344\272\244\345\206\205\345\256\271\350\277\207\351\225\277\357\274\214\350\257\267\347\262\276\347\256\200\345\220\216\351\207\215\350\257\225\343\200\202'};\n"
"        feedback('err',errors[r.status]||'\346\223\215\344\275\234\345\244\261\350\264\245\357\274\210'+r.status+'\357\274\211\357\274\214\350\257\267\347\250\215\345\220\216\351\207\215\350\257\225\343\200\202');\n"
"      }).catch(function(){\n"
"        busy(false);feedback('err','\350\277\236\346\216\245\344\270\255\346\226\255\357\274\214\347\273\223\346\236\234\345\260\232\346\234\252\347\241\256\350\256\244\343\200\202\350\257\267\346\237\245\347\234\213 D1 \346\214\207\347\244\272\347\201\257\346\210\226\351\207\215\350\277\236\347\203\255\347\202\271\346\240\270\345\257\271\343\200\202');\n"
"      });\n"
"  }\n"
"  save.onclick=function(){submit(false);};\n"
"  cancel.onclick=function(){submit(true);};\n"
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
