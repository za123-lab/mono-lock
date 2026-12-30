package cn.edu.hbua.mono

import android.app.Activity
import android.app.Dialog
import android.content.Context
import android.graphics.*
import android.graphics.drawable.ColorDrawable
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.view.*
import android.widget.*
import androidx.core.graphics.PathParser

internal val paper = Color.rgb(245,245,242)
internal val ink = Color.rgb(32,34,32)
internal val graphite = Color.rgb(27,29,28)
internal val gray = Color.rgb(107,109,106)
internal val line = Color.rgb(224,222,216)
internal val signal = Color.rgb(245,104,50)
internal fun Context.dp(n: Int) = (resources.displayMetrics.density*n + .5f).toInt()
internal fun Context.box(color: Int, radius: Int = 10, border: Int = 0) = GradientDrawable().apply {
    setColor(color)
    cornerRadius = dp(radius).toFloat()
    if (border != 0) setStroke(dp(1),border)
}
internal fun Context.label(value: String, size: Int, bold: Boolean = false, tint: Int = ink) = TextView(this).apply {
    text = value
    textSize = size.toFloat()
    setTextColor(tint)
    includeFontPadding = false
    if (bold) setTypeface(typeface, Typeface.BOLD)
    setLineSpacing(dp(3).toFloat(),1f)
}
internal fun Context.row() = LinearLayout(this).apply { gravity=Gravity.CENTER_VERTICAL }
internal fun Context.column() = LinearLayout(this).apply { orientation=LinearLayout.VERTICAL }
internal fun LinearLayout.add(child: View, top: Int = 0, height: Int = -2, width: Int = -1, weight: Float = 0f) {
    addView(child,LinearLayout.LayoutParams(if(width>0) context.dp(width) else width,
        if(height>0) context.dp(height) else height, weight).apply { topMargin=context.dp(top) })
}
internal fun Context.rule() = View(this).apply { setBackgroundColor(line) }

internal enum class Mark(val shape: String) {
    BRAND("M3 20V4L12 14L21 4V20"),
    SCAN("M3 8V4Q3 3 4 3H8 M16 3H20Q21 3 21 4V8 M21 16V20Q21 21 20 21H16 M8 21H4Q3 21 3 20V16 M4 12H20"),
    EXIT("M12 3H5Q3 3 3 5V19Q3 21 5 21H12 M10 12H22 M17 7L22 12L17 17"),
    BACK("M14 5L7 12L14 19"),
    CLOSE("M5 5L19 19M19 5L5 19"),
    ARROW("M3 12H21M15 6L21 12L15 18"),
    HUB("M3 12H21V20H3Z M6 16H7M10 16H11 M6 6Q12 1 18 6 M9 9Q12 6 15 9"),
    TORCH("M6 3H18V8L15 12V21H9V12L6 8Z M6 7H18 M12 14V16"),
    CLEAR("M3 6H21M6 6L7 21H17L18 6M9 6V3H15V6M10 10V17M14 10V17")
}

internal class Glyph(ctx: Context, private val mark: Mark, private val tint: Int = ink) : View(ctx) {
    private val path = PathParser.createPathFromPathData(mark.shape)
    private val pen = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style=Paint.Style.STROKE
        strokeWidth=if(mark==Mark.BRAND) 2.5f else 1.7f
        strokeJoin=Paint.Join.ROUND
        strokeCap=Paint.Cap.ROUND
        color=tint
    }
    override fun onDraw(c: Canvas) {
        val scale = minOf(width,height)/24f
        c.translate((width-24*scale)/2,(height-24*scale)/2)
        c.scale(scale,scale)
        pen.color=tint
        pen.style=Paint.Style.STROKE
        c.drawPath(path,pen)
        if(mark==Mark.BRAND){
            pen.color=signal
            pen.style=Paint.Style.FILL
            c.drawCircle(12f,20f,1.9f,pen)
        }
    }
}
internal fun Context.brand() = row().apply {
    add(Glyph(context,Mark.BRAND),height=24,width=24)
    add(label("  门序",17,true),width=-2)
    add(label("  MONO",12,true).apply { letterSpacing=.17f },width=-2)
}
internal fun Context.action(title: String, mark: Mark?=null, primary: Boolean=false,
                            flat: Boolean=false, dark: Boolean=false, onTap: ()->Unit) = row().apply {
    val fg=if(primary || dark) Color.WHITE else ink
    gravity=Gravity.CENTER
    val bg=box(if(primary) ink else Color.TRANSPARENT,10,if(primary||flat||dark) 0 else Color.rgb(207,205,198))
    background=RippleDrawable(android.content.res.ColorStateList.valueOf(if(primary||dark) 0x30ffffff else 0x16202220),bg,box(Color.WHITE))
    contentDescription=title
    isFocusable=true
    setOnClickListener { onTap() }
    mark?.let { add(Glyph(context,it,fg),height=19,width=19) }
    add(label(if(mark==null) title else "  $title",if(flat) 14 else 16,!flat,fg).apply {
        importantForAccessibility=View.IMPORTANT_FOR_ACCESSIBILITY_NO
    },width=-2)
    accessibilityDelegate=object:View.AccessibilityDelegate(){
        override fun onInitializeAccessibilityNodeInfo(host:View, info:android.view.accessibility.AccessibilityNodeInfo){
            super.onInitializeAccessibilityNodeInfo(host,info)
            info.className="android.widget.Button"
        }
    }
}
internal fun Activity.sheet(title: String, body: String, ok: String, mark: Mark,
                            cancel: (() -> Unit)? = null, accept: () -> Unit) {
    val dialog=Dialog(this)
    dialog.requestWindowFeature(Window.FEATURE_NO_TITLE)
    val stack=column().apply {
        background=box(paper,20)
        setPadding(dp(24),dp(24),dp(24),dp(22))
        add(Glyph(context,mark),height=28,width=28)
        add(label(title,23,true),18)
        add(label(body,15,false,Color.rgb(74,76,74)),12)
        add(rule(),22,1)
        val buttons=row()
        if(cancel!=null){
            buttons.add(action("取消"){dialog.cancel()},height=48,width=0,weight=1f)
            buttons.add(View(context),width=12,height=1)
        }
        buttons.add(action(ok,primary=true){dialog.dismiss();accept()},height=48,width=0,weight=1f)
        add(buttons,20)
    }
    dialog.setContentView(ScrollView(this).apply { addView(stack) })
    dialog.setOnCancelListener { cancel?.invoke() }
    dialog.window?.apply {
        setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
        setDimAmount(.47f)
        addFlags(WindowManager.LayoutParams.FLAG_SECURE)
    }
    dialog.show()
    dialog.window?.setLayout(minOf(resources.displayMetrics.widthPixels-dp(40),dp(410)), -2)
    stack.translationY=dp(12).toFloat()
    stack.alpha=0f
    stack.animate().alpha(1f).translationY(0f).setDuration(180).start()
}
