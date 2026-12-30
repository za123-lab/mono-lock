package cn.edu.hbua.mono

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Color
import android.graphics.Typeface
import android.net.http.SslError
import android.os.Bundle
import android.view.*
import android.webkit.*
import android.widget.*

class MainActivity : Activity() {
    private val prefs by lazy { getSharedPreferences("mono", MODE_PRIVATE) }
    private var page: WebView? = null
    private var address = ""
    private var pausedAt = 0L
    private var active = false
    private lateinit var content: LinearLayout
    private lateinit var field: EditText
    private lateinit var note: TextView

    override fun onCreate(state: Bundle?) {
        super.onCreate(state)
        androidx.core.view.WindowCompat.getInsetsController(window,window.decorView).apply {
            isAppearanceLightStatusBars=true
            isAppearanceLightNavigationBars=true
        }
        WebView.setWebContentsDebuggingEnabled(false)
        content = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(paper)
            setOnApplyWindowInsetsListener { view, insets ->
                if (android.os.Build.VERSION.SDK_INT >= 30) {
                    val p = insets.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout() or WindowInsets.Type.ime())
                    view.setPadding(p.left,p.top,p.right,p.bottom)
                }
                insets
            }
        }
        setContentView(content)
        address = prefs.getString("address","").orEmpty()
        home()
    }

    private fun home(message: String = "") {
        destroyPage()
        content.removeAllViews()
        window.clearFlags(WindowManager.LayoutParams.FLAG_SECURE)
        val stack = column().apply { setPadding(dp(24),dp(14),dp(24),dp(32)) }
        content.addView(ScrollView(this).apply { addView(stack) })
        stack.add(brand(),height=42)
        stack.add(rule(),12,1)
        stack.add(label("连接电脑网关",28,true),32)
        stack.add(label("手机与电脑连接同一 Wi-Fi，打开电脑管理台右上角的「网关」。",15,false,gray),12)
        stack.add(action("扫描网关二维码",Mark.SCAN,true){scan()},24,54)
        stack.add(rule(),30,1)
        stack.add(label("网关地址",15,true),24)
        field=EditText(this).apply {
            hint="https://192.168.1.10:8443/"
            setText(address)
            setTextColor(ink)
            setHintTextColor(gray)
            textSize=15f
            setSingleLine()
            inputType=android.text.InputType.TYPE_CLASS_TEXT or android.text.InputType.TYPE_TEXT_VARIATION_URI
            typeface=Typeface.MONOSPACE
            background=box(Color.WHITE,10,line)
            setPadding(dp(14),0,dp(14),0)
            imeOptions=android.view.inputmethod.EditorInfo.IME_ACTION_GO
            setOnEditorActionListener { _,_,_ -> confirm(text.toString()); true }
            setOnFocusChangeListener { _,focus -> background=box(Color.WHITE,10,if(focus) ink else line) }
        }
        stack.add(field,12,52)
        stack.add(action("连接网关",Mark.ARROW){ confirm(field.text.toString()) },14,52)
        note=label(message,14,false,Color.rgb(168,53,44))
        stack.add(note,12)
        if (prefs.contains("address")) stack.add(action("忘记此网关",Mark.CLEAR,flat=true) {
            sheet("忘记此网关？","将清除保存的地址和本机登录信息。","忘记",Mark.CLEAR,{}) {
                prefs.edit().clear().apply()
                address=""
                WebStorage.getInstance().deleteAllData()
                CookieManager.getInstance().removeAllCookies(null)
                home()
            }
        },4,48)
        stack.add(label("仅连接受信任的局域网 HTTPS 地址。二维码只包含地址，不包含登录凭据。",13,false,gray),18)
    }

    private fun scan() {
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(Manifest.permission.CAMERA),10)
            return
        }
        startActivityForResult(Intent(this,ScannerActivity::class.java),11)
    }

    override fun onRequestPermissionsResult(code: Int, permissions: Array<out String>, results: IntArray) {
        super.onRequestPermissionsResult(code,permissions,results)
        if (code == 10 && results.firstOrNull() == PackageManager.PERMISSION_GRANTED) scan()
        else note.text = "未开启相机，可手动输入网关地址。"
    }

    override fun onActivityResult(request: Int, result: Int, data: Intent?) {
        super.onActivityResult(request,result,data)
        if (request == 11 && result == RESULT_OK) {
            val value = data?.getStringExtra("address") ?: return
            confirm(value)
        }
    }

    private fun confirm(raw: String) {
        val value = Endpoint.parse(raw)
        if (value == null) {
            note.text = "地址无效，请使用电脑显示的 HTTPS 私网 IP、端口和根路径。"
            return
        }
        field.setText(value)
        sheet("核对电脑网关",value+"\n\n请确认地址与电脑显示一致。","连接",Mark.HUB,{}) {
            address=value
            connect(value)
        }
    }

    @SuppressLint("SetJavaScriptEnabled")
    private fun connect(url: String) {
        content.removeAllViews()
        window.addFlags(WindowManager.LayoutParams.FLAG_SECURE)
        val loading=label("正在连接网关…",15,false,gray).apply { gravity=Gravity.CENTER }
        content.add(loading,height=70)
        val browser = WebView(this)
        page = browser
        content.addView(browser,LinearLayout.LayoutParams(-1,0,1f))
        browser.settings.apply {
            javaScriptEnabled = true
            domStorageEnabled = true
            allowContentAccess = false
            allowFileAccess = false
            mixedContentMode = WebSettings.MIXED_CONTENT_NEVER_ALLOW
            javaScriptCanOpenWindowsAutomatically = false
            setSupportMultipleWindows(false)
            cacheMode = WebSettings.LOAD_NO_CACHE
            setGeolocationEnabled(false)
        }
        browser.importantForAutofill = View.IMPORTANT_FOR_AUTOFILL_NO_EXCLUDE_DESCENDANTS
        browser.setDownloadListener { _,_,_,_,_ -> sheet("下载文件","请在电脑管理台下载文件。","知道了",Mark.HUB) {} }
        browser.webViewClient = object : WebViewClient() {
            private fun fail(message: String) {
                browser.post { if (browser === page) home(message) }
            }
            override fun shouldOverrideUrlLoading(v: WebView, r: WebResourceRequest): Boolean {
                if (r.url.toString()=="mono-lock://disconnect/") {
                    if (r.isForMainFrame && r.hasGesture() && page===v && v.url?.substringBefore('#')==url)
                        leave()
                    return true
                }
                return !r.isForMainFrame || r.url.toString().substringBefore('#') != url
            }
            override fun shouldInterceptRequest(v: WebView, r: WebResourceRequest): WebResourceResponse? {
                if (r.method == "GET" && r.url.toString().startsWith(url)) return null
                return WebResourceResponse("text/plain","utf-8",403,"Forbidden",emptyMap(),null)
            }
            override fun onReceivedSslError(v: WebView, h: SslErrorHandler, e: SslError) {
                h.cancel()
                fail("证书不受信任、已过期或 IP 不匹配。请检查电脑证书。")
            }
            override fun onReceivedError(v: WebView, r: WebResourceRequest, e: WebResourceError) {
                if (r.isForMainFrame) fail("连接失败，请检查 Wi-Fi、网关地址与 HTTPS 证书。")
            }
            override fun onReceivedHttpError(v: WebView, r: WebResourceRequest, e: WebResourceResponse) {
                if (r.isForMainFrame) fail("网关拒绝访问，请核对地址。")
            }
            override fun onPageFinished(v: WebView, current: String) {
                if (page !== v || current.substringBefore('#') != url) return
                v.evaluateJavascript("Boolean(document.getElementById('login-form'))") { ok ->
                    if (page !== v) return@evaluateJavascript
                    if (ok != "true") { fail("未找到门序管理台。"); return@evaluateJavascript }
                    prefs.edit().putString("address",url).apply()
                    loading.visibility=View.GONE
                    v.evaluateJavascript("""
                        (() => {
                        if (document.getElementById('mono-disconnect')) return;
                        function entry(id, text, anchor, classes, after=false) {
                          const target=document.getElementById(anchor);
                          if (!target) return;
                          const button=document.createElement('button');
                          button.id=id;
                          button.type='button';
                          button.className=classes;
                          button.textContent=text;
                          button.addEventListener('click', () => { location.href='mono-lock://disconnect/'; });
                          if (after) target.after(button);
                          else target.before(button);
                        }
                        entry('mono-disconnect','断开网关','more-logout','btn btn--quiet btn--block');
                        entry('mono-switch','更换网关','login-btn','btn btn--quiet btn--block',true);
                        if (window.matchMedia('(min-width: 901px)').matches) {
                          entry('mono-wide-disconnect','断开网关','logout-btn-2','btn btn--quiet');
                        }
                        for (const id of ['roster-template','roster-export','roster-open']) {
                          const b = document.getElementById(id);
                          if (b) b.addEventListener('click',e=>{
                            e.preventDefault(); e.stopImmediatePropagation();
                            alert('请在电脑管理台办理名单导入和导出。');
                          },true);
                        }
                        })();
                    """.trimIndent(),null)
                }
            }
        }
        browser.webChromeClient = object: WebChromeClient() {
            override fun onJsAlert(view: WebView, origin: String, message: String, result: JsResult): Boolean {
                sheet("门序管理台",message,"知道了",Mark.HUB,{result.cancel()}){result.confirm()}
                return true
            }
            override fun onJsConfirm(view: WebView, origin: String, message: String, result: JsResult): Boolean {
                sheet("确认操作",message,"确认",Mark.HUB,{result.cancel()}){result.confirm()}
                return true
            }
        }
        browser.loadUrl(url)
        browser.postDelayed({
            if (page === browser && browser.progress < 100) home("连接超时，请检查电脑端手机管理入口。")
        },20000)
    }

    private fun leave() {
        sheet("断开网关？","将清除本机登录状态，电脑网关继续运行。离线时无法确认服务端注销。","断开",Mark.EXIT,{}) {
            val v=page ?: return@sheet
            v.evaluateJavascript("document.getElementById('logout-btn')?.click()",null)
            v.postDelayed({ if(page===v) home("已断开，请勿重复提交结果未知的操作。") },350)
        }
    }

    @Suppress("DEPRECATION","OVERRIDE_DEPRECATION")
    override fun onBackPressed() {
        val v = page ?: return super.onBackPressed()
        v.evaluateJavascript("""(function(){
          const d=document.querySelector('dialog[open]');
          if(d){if(d.dispatchEvent(new Event('cancel',{cancelable:true}))&&d.open)d.close();return true;}
          if(!document.getElementById('gate')?.hidden) return "login";
          if(location.hash && location.hash!=='#overview'){location.hash='overview';return true;}
          return false;
        })()""") { value ->
            if (page === v) when (value) {
                "\"login\"" -> home()
                "false" -> moveTaskToBack(true)
            }
        }
    }
    override fun onPause() {
        active = false
        pausedAt = android.os.SystemClock.elapsedRealtime()
        page?.visibility = View.INVISIBLE
        super.onPause()
    }
    override fun onResume() {
        super.onResume()
        active = true
        val v = page ?: return
        if (pausedAt != 0L) {
            // Reload GET only. The gateway must resume the session and fetch fresh state.
            v.reload()
            v.post { if (active && page === v) v.visibility = View.VISIBLE }
        }
    }
    private fun destroyPage() {
        val v = page ?: return
        page = null
        content.removeView(v)
        v.stopLoading()
        v.clearCache(true)
        v.clearHistory()
        v.destroy()
    }
    override fun onDestroy() {
        destroyPage()
        super.onDestroy()
    }
}
