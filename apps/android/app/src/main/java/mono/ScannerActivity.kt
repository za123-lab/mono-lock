package cn.edu.hbua.mono

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.graphics.*
import android.os.Bundle
import android.view.*
import android.widget.*
import com.google.zxing.BarcodeFormat
import com.journeyapps.barcodescanner.BarcodeView
import com.journeyapps.barcodescanner.DefaultDecoderFactory
import com.journeyapps.barcodescanner.Size

class ScannerActivity : Activity() {
    private lateinit var camera: BarcodeView
    private var light=false
    override fun onCreate(state: Bundle?) {
        super.onCreate(state)
        window.addFlags(WindowManager.LayoutParams.FLAG_SECURE)
        val root = FrameLayout(this).apply { setBackgroundColor(graphite) }
        val side=(minOf(resources.displayMetrics.widthPixels,resources.displayMetrics.heightPixels)*.69f).toInt()
        camera=BarcodeView(this).apply {
            decoderFactory=DefaultDecoderFactory(listOf(BarcodeFormat.QR_CODE))
            framingRectSize=Size(side,side)
        }
        root.addView(camera)
        root.addView(Finder(this,side.toFloat()))
        val top=column().apply {
            setPadding(dp(24),dp(46),dp(24),0)
            add(action("返回",Mark.BACK,flat=true,dark=true){finish()},height=48,width=76)
            add(label("扫描网关二维码",26,true,Color.WHITE),12)
            add(label("打开电脑管理台右上角的「网关」",14,false,Color.LTGRAY),10)
        }
        root.addView(top,FrameLayout.LayoutParams(-1,-2,Gravity.TOP))
        val bottom=column().apply {
            gravity=Gravity.CENTER_HORIZONTAL
            setPadding(dp(24),0,dp(24),dp(44))
            if(packageManager.hasSystemFeature(android.content.pm.PackageManager.FEATURE_CAMERA_FLASH)) {
                val torch=action("手电筒",Mark.TORCH,flat=true,dark=true){}
                torch.setOnClickListener {
                    light=!light
                    camera.setTorch(light)
                    val title=if(light) "关闭手电筒" else "打开手电筒"
                    (torch.getChildAt(1) as TextView).text="  $title"
                    torch.contentDescription=title
                }
                add(torch,height=48,width=168)
            }
            add(action("手动输入地址",flat=true,dark=true){finish()},6,48,180)
        }
        root.addView(bottom,FrameLayout.LayoutParams(-1,-2,Gravity.BOTTOM))
        setContentView(root)
        camera.decodeSingle { result ->
            setResult(RESULT_OK,Intent().putExtra("address",result.text))
            finish()
        }
    }
    override fun onResume(){super.onResume(); camera.resume()}
    override fun onPause(){camera.pause();super.onPause()}
}

private class Finder(ctx:Context, private val side:Float): View(ctx) {
    private val paint=Paint(Paint.ANTI_ALIAS_FLAG)
    private val cutout=Path()
    private val corner=Path()
    private val unit=resources.displayMetrics.density
    private val area=RectF()
    override fun onSizeChanged(w:Int,h:Int,oldw:Int,oldh:Int){
        val l=(w-side)/2
        val t=(h-side)/2
        area.set(l,t,l+side,t+side)
        cutout.reset()
        cutout.fillType=Path.FillType.EVEN_ODD
        cutout.addRect(0f,0f,w.toFloat(),h.toFloat(),Path.Direction.CW)
        cutout.addRoundRect(area,16*unit,16*unit,Path.Direction.CW)
        corner.reset()
        corner.moveTo(l,t+38*unit)
        corner.lineTo(l,t+16*unit)
        corner.quadTo(l,t,l+16*unit,t)
        corner.lineTo(l+38*unit,t)
    }
    override fun onDraw(c:Canvas){
        paint.style=Paint.Style.FILL
        paint.color=0xb01b1d1c.toInt()
        c.drawPath(cutout,paint)
        paint.style=Paint.Style.STROKE
        paint.strokeWidth=3*unit
        paint.strokeCap=Paint.Cap.ROUND
        paint.color=Color.WHITE
        repeat(4){c.drawPath(corner,paint);c.rotate(90f,width/2f,height/2f)}
        paint.color=signal
        paint.strokeWidth=2*unit
        val f=(android.os.SystemClock.uptimeMillis()%3400)/1700f
        val y=area.top+side*(.08f+.84f*(1-kotlin.math.abs(f-1)))
        c.drawLine(area.left+14*unit,y,area.right-14*unit,y,paint)
        postInvalidateOnAnimation()
    }
}
