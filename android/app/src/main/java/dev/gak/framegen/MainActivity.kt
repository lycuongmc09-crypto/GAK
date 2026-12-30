package dev.gak.framegen

import android.Manifest
import android.app.Activity
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Typeface
import android.media.projection.MediaProjectionConfig
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.provider.Settings
import android.util.TypedValue
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.CheckBox
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.TextView
import android.widget.Toast
import dev.gak.framegen.engine.FgMode
import dev.gak.framegen.engine.FgState
import dev.gak.framegen.engine.Metrics
import dev.gak.framegen.engine.NativeBridge
import dev.gak.framegen.engine.ThermalController
import dev.gak.framegen.overlay.FgAccessibilityService
import dev.gak.framegen.service.FgForegroundService
import dev.gak.framegen.service.ServiceState
import java.util.Locale

/**
 * Single-screen control panel built entirely in code (no XML layout, no AndroidX).
 */
class MainActivity : Activity() {

    private lateinit var statusView: TextView
    private lateinit var hudView: TextView
    private lateinit var modeGroup: RadioGroup
    private lateinit var rbPass: RadioButton
    private lateinit var rbBlend: RadioButton
    private lateinit var rbFlow: RadioButton
    private lateinit var hzGroup: RadioGroup
    private lateinit var rb60: RadioButton
    private lateinit var rb120: RadioButton
    private lateinit var flowLabel: TextView
    private lateinit var flowSeek: SeekBar
    private lateinit var autoBypassCheck: CheckBox

    private var pendingResultCode: Int = RESULT_CANCELED
    private var pendingResultData: Intent? = null
    private var uiReady = false

    private val handler = Handler(Looper.getMainLooper())
    private val refresher = object : Runnable {
        override fun run() {
            refreshUi()
            handler.postDelayed(this, POLL_INTERVAL_MS)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        buildUi()
        maybeRequestNotificationPermission()
    }

    override fun onResume() {
        super.onResume()
        handler.removeCallbacks(refresher)
        handler.post(refresher)
    }

    override fun onPause() {
        handler.removeCallbacks(refresher)
        super.onPause()
    }

    override fun onDestroy() {
        handler.removeCallbacks(refresher)
        super.onDestroy()
    }

    // ---------------------------------------------------------------------
    // UI
    // ---------------------------------------------------------------------

    private fun dp(value: Int): Int =
        TypedValue.applyDimension(
            TypedValue.COMPLEX_UNIT_DIP, value.toFloat(), resources.displayMetrics
        ).toInt()

    private fun buildUi() {
        val scroll = ScrollView(this).apply { isFillViewport = true }
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(20), dp(20), dp(20), dp(32))
        }
        scroll.addView(
            root,
            ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ),
        )
        setContentView(scroll)

        fun addBlock(view: View, top: Int = 0, bottom: Int = 0) {
            val lp = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
            lp.topMargin = dp(top)
            lp.bottomMargin = dp(bottom)
            root.addView(view, lp)
        }

        fun sectionLabel(label: String): TextView = TextView(this).apply {
            text = label
            textSize = 15f
            setTypeface(typeface, Typeface.BOLD)
        }

        fun hint(label: String): TextView = TextView(this).apply {
            text = label
            textSize = 12f
            setTextColor(0xFF546E7A.toInt())
        }

        // Title
        val title = TextView(this).apply {
            text = "FrameGen"
            textSize = 24f
            setTypeface(typeface, Typeface.BOLD)
        }
        addBlock(title, bottom = 2)
        addBlock(hint("Frame generation 2x cho Android 13+ (arm64-v8a)"), bottom = 12)

        // Status
        statusView = TextView(this).apply {
            textSize = 12f
            setTypeface(Typeface.MONOSPACE)
            setTextColor(0xFF263238.toInt())
            setBackgroundColor(0xFFECEFF1.toInt())
            setPadding(dp(10), dp(8), dp(10), dp(8))
            text = "Đang khởi động..."
        }
        addBlock(statusView, bottom = 14)

        // Mode
        addBlock(sectionLabel("Chế độ"))
        modeGroup = RadioGroup(this).apply { orientation = RadioGroup.VERTICAL }
        rbPass = RadioButton(this).apply {
            id = View.generateViewId()
            text = "PASSTHROUGH — chỉ hiển thị frame gốc"
        }
        rbBlend = RadioButton(this).apply {
            id = View.generateViewId()
            text = "BLEND_2X — trộn 50% (kiểm nhịp)"
        }
        rbFlow = RadioButton(this).apply {
            id = View.generateViewId()
            text = "FLOW_2X — nội suy optical flow"
        }
        modeGroup.addView(rbPass)
        modeGroup.addView(rbBlend)
        modeGroup.addView(rbFlow)
        modeGroup.check(rbFlow.id)
        modeGroup.setOnCheckedChangeListener { _, _ -> sendConfigUpdate() }
        addBlock(modeGroup, bottom = 8)

        // Flow scale
        flowLabel = TextView(this).apply {
            textSize = 13f
            text = "Flow scale: 0.50"
        }
        addBlock(flowLabel, top = 4)
        flowSeek = SeekBar(this).apply {
            max = 75 // progress 0..75 => scale 0.25..1.00
            progress = 25
        }
        flowSeek.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                updateFlowLabel()
                if (fromUser) sendConfigUpdate()
            }

            override fun onStartTrackingTouch(seekBar: SeekBar?) {}
            override fun onStopTrackingTouch(seekBar: SeekBar?) {}
        })
        addBlock(flowSeek)
        updateFlowLabel()

        // Target Hz
        addBlock(sectionLabel("Tần số đích"), top = 8)
        hzGroup = RadioGroup(this).apply { orientation = RadioGroup.HORIZONTAL }
        rb60 = RadioButton(this).apply {
            id = View.generateViewId()
            text = "60 Hz"
        }
        rb120 = RadioButton(this).apply {
            id = View.generateViewId()
            text = "120 Hz"
        }
        hzGroup.addView(rb60)
        hzGroup.addView(rb120)
        hzGroup.check(rb60.id)
        hzGroup.setOnCheckedChangeListener { _, _ -> sendConfigUpdate() }
        addBlock(hzGroup, bottom = 6)

        autoBypassCheck = CheckBox(this).apply {
            text = "Tự động bypass (quá nhiệt / khung đen)"
            isChecked = true
        }
        autoBypassCheck.setOnCheckedChangeListener { _, _ -> sendConfigUpdate() }
        addBlock(autoBypassCheck, top = 4, bottom = 10)

        // Actions
        val btnOverlay = Button(this).apply { text = "Bật Accessibility Overlay" }
        btnOverlay.setOnClickListener { openAccessibilitySettings() }
        addBlock(btnOverlay, top = 6, bottom = 4)

        val btnStart = Button(this).apply { text = "Cấp quyền ghi màn hình & Bật" }
        btnStart.setOnClickListener { requestCaptureAndStart() }
        addBlock(btnStart, top = 4, bottom = 4)

        val btnStop = Button(this).apply { text = "Tắt" }
        btnStop.setOnClickListener { stopFrameGen() }
        addBlock(btnStop, top = 4, bottom = 12)

        // Notes
        addBlock(
            hint(
                "Lưu ý:\n" +
                    "• Trong hộp thoại ghi màn hình, chọn \"Chỉ một ứng dụng\" rồi chọn đúng game hoặc test-scene (tránh chọn toàn màn hình để không tự quay lại FrameGen).\n" +
                    "• Overlay phủ toàn màn hình nhưng xuyên chạm (không chặn thao tác).\n" +
                    "• Thiết bị sẽ nóng hơn; app tự hạ flow scale hoặc bypass khi nhiệt độ tăng.\n" +
                    "• Frame nội suy thêm độ trễ hiển thị; chỉ dùng cho test-scene / game offline / emulator, không dùng cho game online có anti-cheat.\n" +
                    "• Yêu cầu Android 13+ (API 33) và CPU arm64-v8a; chọn \"Chỉ một ứng dụng\" chỉ có trên Android 14+ (Android 13 ghi toàn màn hình, hãy thu nhỏ hoặc tránh để lộ FrameGen)."
            ),
            bottom = 14,
        )

        // Metrics
        addBlock(sectionLabel("HUD / Metrics"))
        hudView = TextView(this).apply {
            textSize = 12f
            setTypeface(Typeface.MONOSPACE)
            setTextColor(0xFF1B5E20.toInt())
            setBackgroundColor(0xFFF1F8E9.toInt())
            setPadding(dp(10), dp(8), dp(10), dp(8))
            text = "Chưa chạy."
        }
        addBlock(hudView, top = 4, bottom = 8)

        uiReady = true
    }

    private fun updateFlowLabel() {
        flowLabel.text = String.format(Locale.US, "Flow scale: %.2f", selectedFlowScale())
    }

    private fun selectedMode(): Int = when (modeGroup.checkedRadioButtonId) {
        rbPass.id -> FgMode.PASSTHROUGH
        rbBlend.id -> FgMode.BLEND_2X
        else -> FgMode.FLOW_2X
    }

    private fun selectedFlowScale(): Float = (flowSeek.progress + 25) / 100f

    private fun selectedTargetHz(): Int = if (hzGroup.checkedRadioButtonId == rb120.id) 120 else 60

    // ---------------------------------------------------------------------
    // Actions
    // ---------------------------------------------------------------------

    private fun toast(message: String) {
        Toast.makeText(this, message, Toast.LENGTH_SHORT).show()
    }

    private fun maybeRequestNotificationPermission() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) return
        try {
            if (checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
                requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), REQ_NOTIFICATIONS)
            }
        } catch (_: Throwable) {
        }
    }

    private fun openAccessibilitySettings() {
        if (FgAccessibilityService.instance != null) {
            toast("Accessibility Overlay đang bật")
            return
        }
        try {
            startActivity(Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS))
            toast("Bật \"FrameGen Overlay\" trong Cài đặt trợ năng rồi quay lại")
        } catch (t: Throwable) {
            toast("Không mở được Cài đặt trợ năng: ${t.message}")
        }
    }

    private fun requestCaptureAndStart() {
        if (!NativeBridge.available) {
            toast("Không nạp được libfg_android.so (cần bản arm64-v8a)")
            return
        }
        if (FgAccessibilityService.instance == null) {
            toast("Hãy bật Accessibility Overlay trước")
            return
        }
        if (ServiceState.running) {
            toast("FrameGen đang chạy. Nhấn Tắt trước khi bật lại.")
            return
        }
        try {
            val manager = getSystemService(MediaProjectionManager::class.java)
            // API 34+ offers "single app" capture; Android 13 falls back to whole-display capture.
            val intent = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                manager.createScreenCaptureIntent(MediaProjectionConfig.createConfigForUserChoice())
            } else {
                manager.createScreenCaptureIntent()
            }
            startActivityForResult(intent, REQ_CAPTURE)
        } catch (t: Throwable) {
            toast("Không mở được hộp thoại ghi màn hình: ${t.message}")
        }
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != REQ_CAPTURE) return
        if (resultCode != RESULT_OK || data == null) {
            toast("Đã huỷ cấp quyền ghi màn hình")
            return
        }
        // The consent token cannot be reused: keep the latest grant and hand it to the service now.
        pendingResultCode = resultCode
        pendingResultData = data

        val serviceIntent = Intent(this, FgForegroundService::class.java).apply {
            action = FgForegroundService.ACTION_START
            putExtra(FgForegroundService.EXTRA_RESULT_CODE, resultCode)
            putExtra(FgForegroundService.EXTRA_RESULT_DATA, data)
            putExtra(FgForegroundService.EXTRA_MODE, selectedMode())
            putExtra(FgForegroundService.EXTRA_FLOW_SCALE, selectedFlowScale())
            putExtra(FgForegroundService.EXTRA_TARGET_HZ, selectedTargetHz())
            putExtra(FgForegroundService.EXTRA_AUTO_BYPASS, autoBypassCheck.isChecked)
            putExtra(FgForegroundService.EXTRA_HUD_ENABLED, true)
        }
        try {
            startForegroundService(serviceIntent)
        } catch (t: Throwable) {
            toast("Không khởi động được service: ${t.message}")
        }
    }

    private fun sendConfigUpdate() {
        if (!uiReady || !ServiceState.running) return
        val serviceIntent = Intent(this, FgForegroundService::class.java).apply {
            action = FgForegroundService.ACTION_CONFIG
            putExtra(FgForegroundService.EXTRA_MODE, selectedMode())
            putExtra(FgForegroundService.EXTRA_FLOW_SCALE, selectedFlowScale())
            putExtra(FgForegroundService.EXTRA_TARGET_HZ, selectedTargetHz())
            putExtra(FgForegroundService.EXTRA_AUTO_BYPASS, autoBypassCheck.isChecked)
            putExtra(FgForegroundService.EXTRA_HUD_ENABLED, true)
        }
        try {
            startService(serviceIntent)
        } catch (_: Throwable) {
        }
    }

    private fun stopFrameGen() {
        try {
            stopService(Intent(this, FgForegroundService::class.java))
        } catch (t: Throwable) {
            toast("Không dừng được service: ${t.message}")
        }
    }

    // ---------------------------------------------------------------------
    // Polling UI refresh
    // ---------------------------------------------------------------------

    private fun refreshUi() {
        val overlayOn = FgAccessibilityService.instance != null
        val arm64 = Build.SUPPORTED_ABIS.contains("arm64-v8a")
        val sb = StringBuilder()
        sb.append("Thiết bị: Android ").append(Build.VERSION.RELEASE)
            .append(" (API ").append(Build.VERSION.SDK_INT).append(")")
            .append(" | arm64: ").append(if (arm64) "có" else "KHÔNG")
        sb.append("\nNative: ").append(
            if (NativeBridge.available) "libfg_android đã nạp" else "KHÔNG nạp được libfg_android"
        )
        sb.append("\nAccessibility Overlay: ").append(if (overlayOn) "đang bật" else "chưa bật")
        sb.append("\nService: ").append(if (ServiceState.running) "đang chạy" else "dừng")
        if (ServiceState.running) {
            sb.append(" | vào ").append(ServiceState.captureWidth).append("x")
                .append(ServiceState.captureHeight)
            sb.append(" | ra ").append(ServiceState.outputWidth).append("x")
                .append(ServiceState.outputHeight)
            sb.append("\nThermal: ").append(ThermalController.name(ServiceState.thermalLevel))
            sb.append(" | bypass: ").append(ServiceState.bypassReason ?: "không")
        }
        ServiceState.lastError?.let { sb.append("\nLỗi: ").append(it) }
        statusView.text = sb.toString()

        val m = ServiceState.metrics
        hudView.text = when {
            !ServiceState.running ->
                "Chưa chạy. Nhấn \"Cấp quyền ghi màn hình & Bật\" để bắt đầu."
            m == null -> "Đang chờ số liệu metrics..."
            else -> formatHud(m)
        }
    }

    private fun formatHud(m: Metrics): String {
        val sb = StringBuilder()
        sb.append(
            String.format(
                Locale.US,
                "Input: %.1f fps (EMA %.1f ms) | trạng thái: %s",
                m.inputFps, m.emaInputFrameMs, FgState.name(m.state),
            )
        )
        sb.append(
            String.format(
                Locale.US,
                "\nFrames: ingest %d | real %d | interp %d | bypass %d",
                m.framesIngested, m.framesReal, m.framesInterp, m.framesBypassed,
            )
        )
        sb.append(
            String.format(
                Locale.US,
                "\nScene cut %d | black held %d",
                m.framesSceneCut, m.framesBlackHeld,
            )
        )
        sb.append(
            String.format(
                Locale.US,
                "\nGPU: ingest %.2f | flow %.2f | warp %.2f | total %.2f ms",
                m.ingestGpuMs, m.flowGpuMs, m.warpGpuMs, m.totalFgGpuMs,
            )
        )
        sb.append(
            String.format(
                Locale.US,
                "\nFlow scale hiệu dụng: %.2f | thermal: %s",
                m.effectiveFlowScale, ThermalController.name(ServiceState.thermalLevel),
            )
        )
        val reason = ServiceState.bypassReason
        if (reason != null) {
            sb.append("\nBypass lý do: ").append(reason)
        }
        return sb.toString()
    }

    companion object {
        private const val REQ_CAPTURE = 1001
        private const val REQ_NOTIFICATIONS = 1002
        private const val POLL_INTERVAL_MS = 500L
    }
}
