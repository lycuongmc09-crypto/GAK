package dev.gak.framegen.testscene

import android.opengl.GLES30
import android.opengl.GLSurfaceView
import android.opengl.Matrix
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.FloatBuffer
import java.util.concurrent.atomic.AtomicBoolean
import javax.microedition.khronos.egl.EGLConfig
import javax.microedition.khronos.opengles.GL10
import kotlin.math.cos
import kotlin.math.sin

/**
 * Deterministic OpenGL ES 3.0 test scene for frame-generation evaluation.
 *
 * Layout of the frame (top to bottom):
 *  - top 10%: static HUD strip (calibration color blocks, alternating light/dark strip,
 *    static 8-bar yellow/green chart) drawn in NDC with alpha blending;
 *  - 3D scene: perspective camera, ground grid, rotating center cube, horizontally
 *    oscillating cube crossing in front of it, vertically oscillating cube;
 *  - optional touch probe: 24-segment magenta ring drawn in NDC at the touch point.
 */
class SceneRenderer : GLSurfaceView.Renderer {

    fun interface FrameListener {
        fun onFrame()
    }

    @Volatile
    var frameListener: FrameListener? = null

    private val pendingCut = AtomicBoolean(false)

    @Volatile
    private var touchX = 0f

    @Volatile
    private var touchY = 0f

    @Volatile
    private var touchActive = false

    // Render-thread state.
    private var cutEpoch = 0
    private var elapsedSeconds = 0f
    private var lastDrawNs = 0L
    private var aspect = 16f / 9f

    // GL objects.
    private var sceneProgram = 0
    private var hudProgram = 0
    private var cubeVbo = 0
    private var gridVbo = 0
    private var hudVbo = 0
    private var ringVbo = 0
    private var cubeVertexCount = 0
    private var gridVertexCount = 0
    private var hudVertexCount = 0

    private var uMvp = -1
    private var uModel = -1
    private var uColor = -1

    // Scratch matrices.
    private val proj = FloatArray(16)
    private val view = FloatArray(16)
    private val model = FloatArray(16)
    private val temp = FloatArray(16)
    private val mvp = FloatArray(16)

    // Touch ring cache.
    private var ringDirty = false
    private var cachedTouchActive = false
    private var cachedTouchX = Float.NaN
    private var cachedTouchY = Float.NaN
    private val ringData = FloatArray(RING_TOTAL_VERTS * FLOATS_PER_HUD_VERTEX)
    private val ringUpload = directBuffer(RING_TOTAL_VERTS * FLOATS_PER_HUD_VERTEX)

    /** Requests an abrupt palette change, camera jump and rotation jump on the next frame. */
    fun requestSceneCut() {
        pendingCut.set(true)
    }

    /** Normalized device coordinates: x in [-1, 1] left to right, y in [-1, 1] bottom to top. */
    fun setTouch(x: Float, y: Float, active: Boolean) {
        touchX = x
        touchY = y
        touchActive = active
    }

    override fun onSurfaceCreated(gl: GL10?, config: EGLConfig?) {
        lastDrawNs = 0L
        elapsedSeconds = 0f
        ringDirty = true
        cachedTouchActive = false
        cachedTouchX = Float.NaN
        cachedTouchY = Float.NaN

        setupPrograms()
        setupGeometry()

        GLES30.glDisable(GLES30.GL_DITHER)
        GLES30.glClearColor(0.03f, 0.05f, 0.10f, 1f)
    }

    override fun onSurfaceChanged(gl: GL10?, width: Int, height: Int) {
        GLES30.glViewport(0, 0, width, height)
        aspect = width.toFloat() / height.coerceAtLeast(1).toFloat()
        ringDirty = true
    }

    override fun onDrawFrame(gl: GL10?) {
        val now = System.nanoTime()
        if (lastDrawNs != 0L) {
            val dt = (now - lastDrawNs) / 1_000_000_000f
            elapsedSeconds += dt.coerceIn(0f, MAX_DT_SECONDS)
        }
        lastDrawNs = now

        if (pendingCut.getAndSet(false)) {
            cutEpoch++
        }
        val palette = cutEpoch % 4

        // Snapshot touch state.
        val active = touchActive
        val tx = touchX
        val ty = touchY
        if (active != cachedTouchActive) {
            cachedTouchActive = active
            ringDirty = true
        }
        if (active && (tx != cachedTouchX || ty != cachedTouchY)) {
            cachedTouchX = tx
            cachedTouchY = ty
            ringDirty = true
        }

        val bg = BG_PALETTES[palette]
        GLES30.glClearColor(bg[0], bg[1], bg[2], 1f)
        GLES30.glClear(GLES30.GL_COLOR_BUFFER_BIT or GLES30.GL_DEPTH_BUFFER_BIT)

        GLES30.glEnable(GLES30.GL_DEPTH_TEST)
        GLES30.glDepthFunc(GLES30.GL_LEQUAL)
        GLES30.glEnable(GLES30.GL_CULL_FACE)
        GLES30.glCullFace(GLES30.GL_BACK)
        GLES30.glFrontFace(GLES30.GL_CCW)
        GLES30.glDisable(GLES30.GL_BLEND)

        val camOffset = CAM_OFFSETS[palette]
        Matrix.perspectiveM(proj, 0, 46f, aspect, 0.1f, 100f)
        Matrix.setLookAtM(
            view, 0,
            camOffset[0], camOffset[1], CAMERA_Z,
            0f, 0f, 0f,
            0f, 1f, 0f
        )

        GLES30.glUseProgram(sceneProgram)

        // Ground grid.
        bindSceneAttributes(gridVbo)
        Matrix.setIdentityM(model, 0)
        Matrix.multiplyMM(temp, 0, view, 0, model, 0)
        Matrix.multiplyMM(mvp, 0, proj, 0, temp, 0)
        GLES30.glUniformMatrix4fv(uMvp, 1, false, mvp, 0)
        GLES30.glUniformMatrix4fv(uModel, 1, false, model, 0)
        val gc = GRID_COLORS[palette]
        GLES30.glUniform4f(uColor, gc[0], gc[1], gc[2], 1f)
        GLES30.glDrawArrays(GLES30.GL_LINES, 0, gridVertexCount)

        // Cubes.
        bindSceneAttributes(cubeVbo)
        val t = elapsedSeconds

        val center = CENTER_COLORS[palette]
        drawCube(
            x = 0f, y = 0.02f, z = 0f, size = CENTER_CUBE_SIZE,
            angleY = 35f + t * 38f + cutEpoch * 67f,
            angleX = 22f + t * 21f + cutEpoch * 31f,
            color = center
        )

        val horiz = HORIZONTAL_COLORS[palette]
        drawCube(
            x = sin(t * 1.1f) * 1.02f,
            y = 0.06f * sin(t * 2.2f),
            z = HORIZONTAL_CUBE_Z,
            size = HORIZONTAL_CUBE_SIZE,
            angleY = t * 55f + cutEpoch * 45f,
            angleX = 20f + t * 17f,
            color = horiz
        )

        val vert = VERTICAL_COLORS[palette]
        drawCube(
            x = VERTICAL_CUBE_X,
            y = sin(t * 0.9f + 0.7f) * 0.95f,
            z = VERTICAL_CUBE_Z,
            size = VERTICAL_CUBE_SIZE,
            angleY = 25f + t * 29f,
            angleX = t * 47f + cutEpoch * 53f,
            color = vert
        )

        // Static HUD and touch ring.
        GLES30.glDisable(GLES30.GL_DEPTH_TEST)
        GLES30.glDisable(GLES30.GL_CULL_FACE)
        GLES30.glEnable(GLES30.GL_BLEND)
        GLES30.glBlendFunc(GLES30.GL_SRC_ALPHA, GLES30.GL_ONE_MINUS_SRC_ALPHA)

        GLES30.glUseProgram(hudProgram)
        bindHudAttributes(hudVbo)
        GLES30.glDrawArrays(GLES30.GL_TRIANGLES, 0, hudVertexCount)

        if (cachedTouchActive) {
            if (ringDirty) {
                buildRingData()
                uploadRing()
                ringDirty = false
            }
            bindHudAttributes(ringVbo)
            GLES30.glDrawArrays(GLES30.GL_TRIANGLE_FAN, 0, RING_FAN_VERTS)
            GLES30.glLineWidth(3f)
            GLES30.glDrawArrays(GLES30.GL_LINE_LOOP, RING_FAN_VERTS, RING_SEGMENTS)
            GLES30.glLineWidth(1f)
        }

        GLES30.glDisableVertexAttribArray(0)
        GLES30.glDisableVertexAttribArray(1)
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, 0)
        GLES30.glUseProgram(0)

        frameListener?.onFrame()
    }

    private fun bindSceneAttributes(vbo: Int) {
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo)
        GLES30.glEnableVertexAttribArray(0)
        GLES30.glVertexAttribPointer(0, 3, GLES30.GL_FLOAT, false, SCENE_VERTEX_STRIDE, 0)
        GLES30.glEnableVertexAttribArray(1)
        GLES30.glVertexAttribPointer(1, 3, GLES30.GL_FLOAT, false, SCENE_VERTEX_STRIDE, NORMAL_OFFSET)
    }

    private fun bindHudAttributes(vbo: Int) {
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo)
        GLES30.glEnableVertexAttribArray(0)
        GLES30.glVertexAttribPointer(0, 2, GLES30.GL_FLOAT, false, HUD_VERTEX_STRIDE, 0)
        GLES30.glEnableVertexAttribArray(1)
        GLES30.glVertexAttribPointer(1, 4, GLES30.GL_FLOAT, false, HUD_VERTEX_STRIDE, HUD_COLOR_OFFSET)
    }

    private fun drawCube(
        x: Float,
        y: Float,
        z: Float,
        size: Float,
        angleY: Float,
        angleX: Float,
        color: FloatArray
    ) {
        Matrix.setIdentityM(model, 0)
        Matrix.translateM(model, 0, x, y, z)
        Matrix.rotateM(model, 0, angleY, 0f, 1f, 0f)
        Matrix.rotateM(model, 0, angleX, 1f, 0f, 0f)
        Matrix.scaleM(model, 0, size, size, size)
        Matrix.multiplyMM(temp, 0, view, 0, model, 0)
        Matrix.multiplyMM(mvp, 0, proj, 0, temp, 0)

        GLES30.glUniformMatrix4fv(uMvp, 1, false, mvp, 0)
        GLES30.glUniformMatrix4fv(uModel, 1, false, model, 0)
        GLES30.glUniform4f(uColor, color[0], color[1], color[2], 1f)
        GLES30.glDrawArrays(GLES30.GL_TRIANGLES, 0, cubeVertexCount)
    }

    private fun setupPrograms() {
        val sceneVs = compileShader(GLES30.GL_VERTEX_SHADER, SCENE_VERTEX_SHADER)
        val sceneFs = compileShader(GLES30.GL_FRAGMENT_SHADER, SCENE_FRAGMENT_SHADER)
        sceneProgram = linkProgram(sceneVs, sceneFs)
        uMvp = GLES30.glGetUniformLocation(sceneProgram, "uMvp")
        uModel = GLES30.glGetUniformLocation(sceneProgram, "uModel")
        uColor = GLES30.glGetUniformLocation(sceneProgram, "uColor")

        val hudVs = compileShader(GLES30.GL_VERTEX_SHADER, HUD_VERTEX_SHADER)
        val hudFs = compileShader(GLES30.GL_FRAGMENT_SHADER, HUD_FRAGMENT_SHADER)
        hudProgram = linkProgram(hudVs, hudFs)
    }

    private fun setupGeometry() {
        val cube = buildCubeVertices()
        cubeVertexCount = cube.size / FLOATS_PER_SCENE_VERTEX
        cubeVbo = createVbo(cube)

        val grid = buildGridVertices()
        gridVertexCount = grid.size / FLOATS_PER_SCENE_VERTEX
        gridVbo = createVbo(grid)

        val hud = buildHudVertices()
        hudVertexCount = hud.size / FLOATS_PER_HUD_VERTEX
        hudVbo = createVbo(hud)

        ringVbo = nextVbo()
        val emptyRing = directBuffer(ringData.size)
        emptyRing.position(0)
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, ringVbo)
        GLES30.glBufferData(
            GLES30.GL_ARRAY_BUFFER,
            ringData.size * BYTES_PER_FLOAT,
            emptyRing,
            GLES30.GL_DYNAMIC_DRAW
        )
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, 0)
    }

    private fun nextVbo(): Int {
        val ids = IntArray(1)
        GLES30.glGenBuffers(1, ids, 0)
        return ids[0]
    }

    private fun compileShader(type: Int, source: String): Int {
        val shader = GLES30.glCreateShader(type)
        GLES30.glShaderSource(shader, source)
        GLES30.glCompileShader(shader)
        val status = IntArray(1)
        GLES30.glGetShaderiv(shader, GLES30.GL_COMPILE_STATUS, status, 0)
        if (status[0] == 0) {
            val log = GLES30.glGetShaderInfoLog(shader)
            GLES30.glDeleteShader(shader)
            throw RuntimeException("Shader compile failed: $log")
        }
        return shader
    }

    private fun linkProgram(vs: Int, fs: Int): Int {
        val program = GLES30.glCreateProgram()
        GLES30.glAttachShader(program, vs)
        GLES30.glAttachShader(program, fs)
        GLES30.glLinkProgram(program)
        val status = IntArray(1)
        GLES30.glGetProgramiv(program, GLES30.GL_LINK_STATUS, status, 0)
        if (status[0] == 0) {
            val log = GLES30.glGetProgramInfoLog(program)
            GLES30.glDeleteProgram(program)
            GLES30.glDeleteShader(vs)
            GLES30.glDeleteShader(fs)
            throw RuntimeException("Program link failed: $log")
        }
        GLES30.glDetachShader(program, vs)
        GLES30.glDetachShader(program, fs)
        GLES30.glDeleteShader(vs)
        GLES30.glDeleteShader(fs)
        return program
    }

    private fun createVbo(data: FloatArray): Int {
        val vbo = nextVbo()
        val buffer = directBuffer(data.size)
        buffer.put(data)
        buffer.position(0)
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo)
        GLES30.glBufferData(
            GLES30.GL_ARRAY_BUFFER,
            data.size * BYTES_PER_FLOAT,
            buffer,
            GLES30.GL_STATIC_DRAW
        )
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, 0)
        return vbo
    }

    private fun uploadRing() {
        ringUpload.position(0)
        ringUpload.put(ringData)
        ringUpload.position(0)
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, ringVbo)
        GLES30.glBufferSubData(
            GLES30.GL_ARRAY_BUFFER,
            0,
            ringData.size * BYTES_PER_FLOAT,
            ringUpload
        )
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, 0)
    }

    private fun buildRingData() {
        var i = 0
        val r = RING_RADIUS
        val rx = r / aspect

        // Filled translucent disc: center + 24 perimeter points + closing point.
        i = putRingVertex(i, cachedTouchX, cachedTouchY, 1f, 0.08f, 0.82f, 0.42f)
        for (s in 0..RING_SEGMENTS) {
            val angle = s * TWO_PI / RING_SEGMENTS
            i = putRingVertex(
                i,
                cachedTouchX + cos(angle).toFloat() * rx,
                cachedTouchY + sin(angle).toFloat() * r,
                1f, 0.08f, 0.82f, 0.42f
            )
        }

        // Opaque outline: 24 points drawn as GL_LINE_LOOP.
        for (s in 0 until RING_SEGMENTS) {
            val angle = s * TWO_PI / RING_SEGMENTS
            i = putRingVertex(
                i,
                cachedTouchX + cos(angle).toFloat() * rx,
                cachedTouchY + sin(angle).toFloat() * r,
                1f, 0.15f, 0.95f, 1f
            )
        }
    }

    private fun putRingVertex(
        index: Int,
        x: Float,
        y: Float,
        r: Float,
        g: Float,
        b: Float,
        a: Float
    ): Int {
        var i = index
        ringData[i++] = x
        ringData[i++] = y
        ringData[i++] = r
        ringData[i++] = g
        ringData[i++] = b
        ringData[i++] = a
        return i
    }

    private fun buildCubeVertices(): FloatArray {
        // Each face: normal xyz, tangent xyz (u), bitangent xyz (v), with cross(u, v) == n.
        val faces = arrayOf(
            floatArrayOf(0f, 0f, 1f, 1f, 0f, 0f, 0f, 1f, 0f),
            floatArrayOf(0f, 0f, -1f, -1f, 0f, 0f, 0f, 1f, 0f),
            floatArrayOf(1f, 0f, 0f, 0f, 0f, -1f, 0f, 1f, 0f),
            floatArrayOf(-1f, 0f, 0f, 0f, 0f, 1f, 0f, 1f, 0f),
            floatArrayOf(0f, 1f, 0f, 1f, 0f, 0f, 0f, 0f, -1f),
            floatArrayOf(0f, -1f, 0f, 1f, 0f, 0f, 0f, 0f, 1f)
        )
        val corners = arrayOf(
            floatArrayOf(-1f, -1f), floatArrayOf(1f, -1f), floatArrayOf(1f, 1f),
            floatArrayOf(-1f, -1f), floatArrayOf(1f, 1f), floatArrayOf(-1f, 1f)
        )
        val data = FloatArray(36 * FLOATS_PER_SCENE_VERTEX)
        var i = 0
        for (f in faces) {
            val nx = f[0]
            val ny = f[1]
            val nz = f[2]
            val ux = f[3]
            val uy = f[4]
            val uz = f[5]
            val vx = f[6]
            val vy = f[7]
            val vz = f[8]
            for (c in corners) {
                val a = c[0] * 0.5f
                val b = c[1] * 0.5f
                data[i++] = nx * 0.5f + ux * a + vx * b
                data[i++] = ny * 0.5f + uy * a + vy * b
                data[i++] = nz * 0.5f + uz * a + vz * b
                data[i++] = nx
                data[i++] = ny
                data[i++] = nz
            }
        }
        return data
    }

    private fun buildGridVertices(): FloatArray {
        val data = ArrayList<Float>()
        var v = -GRID_HALF
        while (v <= GRID_HALF + 0.0001f) {
            // Line along Z at x = v.
            addLineVertex(data, v, GRID_Y, -GRID_HALF)
            addLineVertex(data, v, GRID_Y, GRID_HALF)
            // Line along X at z = v.
            addLineVertex(data, -GRID_HALF, GRID_Y, v)
            addLineVertex(data, GRID_HALF, GRID_Y, v)
            v += GRID_STEP
        }
        return data.toFloatArray()
    }

    private fun addLineVertex(data: ArrayList<Float>, x: Float, y: Float, z: Float) {
        data.add(x)
        data.add(y)
        data.add(z)
        data.add(0f)
        data.add(1f)
        data.add(0f)
    }

    private fun buildHudVertices(): FloatArray {
        val data = ArrayList<Float>()
        fun quad(
            x0: Float, y0: Float, x1: Float, y1: Float,
            r: Float, g: Float, b: Float, a: Float
        ) {
            fun vertex(x: Float, y: Float) {
                data.add(x)
                data.add(y)
                data.add(r)
                data.add(g)
                data.add(b)
                data.add(a)
            }
            vertex(x0, y0)
            vertex(x1, y0)
            vertex(x1, y1)
            vertex(x0, y0)
            vertex(x1, y1)
            vertex(x0, y1)
        }

        // Top 10% strip in NDC: y 0.80 .. 1.00, semi-transparent dark backdrop.
        quad(-1f, HUD_BOTTOM, 1f, 1f, 0.02f, 0.03f, 0.06f, 0.72f)

        // 1) Calibration color blocks (static, left).
        val blockColors = arrayOf(
            floatArrayOf(1f, 0.12f, 0.12f),
            floatArrayOf(0.12f, 0.95f, 0.22f),
            floatArrayOf(0.18f, 0.48f, 1f),
            floatArrayOf(1f, 0.88f, 0.12f),
            floatArrayOf(1f, 0.15f, 0.80f),
            floatArrayOf(0.10f, 0.90f, 0.95f),
            floatArrayOf(0.95f, 0.95f, 0.95f)
        )
        var bx = -0.965f
        for (c in blockColors) {
            quad(bx, 0.825f, bx + 0.045f, 0.895f, c[0], c[1], c[2], 1f)
            bx += 0.052f
        }

        // 2) Alternating light/dark strip (static, center).
        val stripCount = 40
        val stripStart = -0.52f
        val stripCell = 0.0255f
        for (i in 0 until stripCount) {
            val x0 = stripStart + i * stripCell
            val x1 = stripStart + (i + 1) * stripCell - 0.0025f
            if (i % 2 == 0) {
                quad(x0, 0.93f, x1, 0.97f, 0.96f, 0.96f, 0.96f, 1f)
            } else {
                quad(x0, 0.93f, x1, 0.97f, 0.10f, 0.11f, 0.14f, 1f)
            }
        }

        // 3) Static 8-bar yellow/green chart (right).
        val barHeights = floatArrayOf(
            0.050f, 0.088f, 0.040f, 0.102f, 0.066f, 0.094f, 0.032f, 0.078f
        )
        val barBaseline = 0.82f
        val barStart = 0.57f
        val barWidth = 0.036f
        val barStep = 0.047f
        for (i in barHeights.indices) {
            val x0 = barStart + i * barStep
            val top = barBaseline + barHeights[i]
            if (i % 2 == 0) {
                quad(x0, barBaseline, x0 + barWidth, top, 1f, 0.86f, 0.14f, 1f)
            } else {
                quad(x0, barBaseline, x0 + barWidth, top, 0.32f, 1f, 0.38f, 1f)
            }
        }

        // Thin baseline under the chart and a divider tick between sections.
        quad(0.57f, 0.812f, 0.90f, 0.817f, 0.50f, 0.56f, 0.66f, 1f)
        quad(-0.535f, 0.82f, -0.530f, 0.90f, 0.50f, 0.56f, 0.66f, 0.85f)
        quad(0.520f, 0.82f, 0.525f, 0.90f, 0.50f, 0.56f, 0.66f, 0.85f)

        return data.toFloatArray()
    }

    private fun directBuffer(sizeFloats: Int): FloatBuffer =
        ByteBuffer.allocateDirect(sizeFloats * BYTES_PER_FLOAT)
            .order(ByteOrder.nativeOrder())
            .asFloatBuffer()

    companion object {
        private const val BYTES_PER_FLOAT = 4
        private const val FLOATS_PER_SCENE_VERTEX = 6
        private const val FLOATS_PER_HUD_VERTEX = 6
        private const val SCENE_VERTEX_STRIDE = FLOATS_PER_SCENE_VERTEX * BYTES_PER_FLOAT
        private const val NORMAL_OFFSET = 3 * BYTES_PER_FLOAT
        private const val HUD_VERTEX_STRIDE = FLOATS_PER_HUD_VERTEX * BYTES_PER_FLOAT
        private const val HUD_COLOR_OFFSET = 2 * BYTES_PER_FLOAT

        private const val MAX_DT_SECONDS = 0.1f
        private const val CAMERA_Z = 4.2f
        private const val CENTER_CUBE_SIZE = 0.62f
        private const val HORIZONTAL_CUBE_SIZE = 0.42f
        private const val HORIZONTAL_CUBE_Z = 1.7f
        private const val VERTICAL_CUBE_SIZE = 0.38f
        private const val VERTICAL_CUBE_X = -1.62f
        private const val VERTICAL_CUBE_Z = 0.25f

        private const val GRID_HALF = 2.4f
        private const val GRID_STEP = 0.4f
        private const val GRID_Y = -1.12f

        private const val HUD_BOTTOM = 0.80f
        private const val RING_SEGMENTS = 24
        private const val RING_FAN_VERTS = RING_SEGMENTS + 2
        private const val RING_TOTAL_VERTS = RING_FAN_VERTS + RING_SEGMENTS
        private const val RING_RADIUS = 0.075f
        private val TWO_PI = Math.PI * 2.0

        // 4 abrupt scene-cut palettes: background, cube colors, grid tint, camera offset.
        private val BG_PALETTES = arrayOf(
            floatArrayOf(0.025f, 0.045f, 0.095f),
            floatArrayOf(0.160f, 0.035f, 0.050f),
            floatArrayOf(0.020f, 0.110f, 0.090f),
            floatArrayOf(0.095f, 0.040f, 0.160f)
        )
        private val CENTER_COLORS = arrayOf(
            floatArrayOf(0.15f, 0.85f, 1.00f),
            floatArrayOf(1.00f, 0.85f, 0.15f),
            floatArrayOf(1.00f, 0.50f, 0.10f),
            floatArrayOf(0.60f, 1.00f, 0.20f)
        )
        private val HORIZONTAL_COLORS = arrayOf(
            floatArrayOf(1.00f, 0.35f, 0.15f),
            floatArrayOf(1.00f, 0.20f, 0.65f),
            floatArrayOf(0.25f, 0.50f, 1.00f),
            floatArrayOf(1.00f, 0.15f, 0.20f)
        )
        private val VERTICAL_COLORS = arrayOf(
            floatArrayOf(0.55f, 1.00f, 0.25f),
            floatArrayOf(0.90f, 0.95f, 1.00f),
            floatArrayOf(1.00f, 0.45f, 0.75f),
            floatArrayOf(0.20f, 0.90f, 0.95f)
        )
        private val GRID_COLORS = arrayOf(
            floatArrayOf(0.22f, 0.36f, 0.50f),
            floatArrayOf(0.50f, 0.24f, 0.26f),
            floatArrayOf(0.18f, 0.42f, 0.36f),
            floatArrayOf(0.38f, 0.26f, 0.52f)
        )
        private val CAM_OFFSETS = arrayOf(
            floatArrayOf(0f, 0f),
            floatArrayOf(0.55f, -0.30f),
            floatArrayOf(-0.60f, 0.32f),
            floatArrayOf(0.35f, 0.38f)
        )

        private const val SCENE_VERTEX_SHADER = """#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
uniform mat4 uMvp;
uniform mat4 uModel;
out vec3 vNormal;
void main() {
    gl_Position = uMvp * vec4(aPos, 1.0);
    vNormal = mat3(uModel) * aNormal;
}
"""

        private const val SCENE_FRAGMENT_SHADER = """#version 300 es
precision mediump float;
in vec3 vNormal;
uniform vec4 uColor;
out vec4 fragColor;
void main() {
    vec3 n = normalize(vNormal);
    float d = max(dot(n, normalize(vec3(0.40, 0.85, 0.55))), 0.0);
    vec3 lit = uColor.rgb * (0.72 + 0.28 * d);
    fragColor = vec4(lit, 1.0);
}
"""

        private const val HUD_VERTEX_SHADER = """#version 300 es
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec4 aColor;
out vec4 vColor;
void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
    vColor = aColor;
}
"""

        private const val HUD_FRAGMENT_SHADER = """#version 300 es
precision mediump float;
in vec4 vColor;
out vec4 fragColor;
void main() {
    fragColor = vColor;
}
"""
    }
}
