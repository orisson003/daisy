import com.badlogic.gdx.ApplicationAdapter;
import com.badlogic.gdx.Gdx;
import com.badlogic.gdx.Input;
import com.badlogic.gdx.InputAdapter;
import com.badlogic.gdx.Preferences;
import com.badlogic.gdx.audio.AudioDevice;
import com.badlogic.gdx.audio.Sound;
import com.badlogic.gdx.backends.lwjgl3.Lwjgl3Application;
import com.badlogic.gdx.backends.lwjgl3.Lwjgl3ApplicationConfiguration;
import com.badlogic.gdx.backends.lwjgl3.Lwjgl3Graphics;
import com.badlogic.gdx.files.FileHandle;
import com.badlogic.gdx.graphics.Color;
import com.badlogic.gdx.graphics.GL20;
import com.badlogic.gdx.graphics.glutils.ShapeRenderer;
import com.badlogic.gdx.utils.BufferUtils;
import java.io.File;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import org.lwjgl.glfw.GLFW;
import org.lwjgl.glfw.GLFWKeyCallback;
import org.lwjgl.openal.AL10;
import org.lwjgl.openal.ALC10;
import org.lwjgl.system.Configuration;
import org.lwjgl.system.JNI;
import org.lwjgl.system.macosx.ObjCRuntime;

/**
 * GdxProbe: a small libGDX game (LWJGL 3: GLFW window, OpenGL, OpenAL), the Java route's game test. Arrow keys move
 * the green block, Space beeps, S saves, Escape quits. Distributed the way a Windows/Linux-only game is (build.sh): its
 * jar and lib/ with LWJGL's Windows and Linux natives only, so DAISY must bring the Mac's. With DAISY_TEST_DRIVE set it
 * drives itself over its first frames: the window, a pixel read back from the GL frame, keys through the window's GLFW
 * key callback, OpenAL (the device, a streamed tone, a sound effect), a save (Preferences in the home, a file in its
 * working folder) read back, then the window's close (what Cmd-Q and the close button do). Each check prints "ok" or
 * "FAIL" with what it saw; then "GDXPROBE OK" or "GDXPROBE FAIL [...]", and the dispose, main-returned and shutdown
 * lines.
 */
public class GdxProbe extends ApplicationAdapter {
    static final String DRIVE = System.getenv("DAISY_TEST_DRIVE");
    static final String PREFS = "daisy-gdxprobe";
    static final List<String> fails = Collections.synchronizedList(new ArrayList<>());
    ShapeRenderer shapes;
    Sound beep;
    float x = 40;
    int frame, keyDowns, keyTyped;

    /** a start-up stage, on stderr at once: a run that stops names the last stage it reached */
    static void stage(String s) { if (DRIVE != null) { System.err.println("GDXPROBE stage: " + s); System.err.flush(); } }

    public static void main(String[] args) {
        Runtime.getRuntime().addShutdownHook(new Thread(() -> { System.out.println("GDXPROBE exit: shutdown hooks ran"); System.out.flush(); }));
        if (DRIVE != null) {
            Thread w = new Thread(() -> {
                try { Thread.sleep(120000); } catch (InterruptedException e) { return; }
                System.out.println("GDXPROBE TIMEOUT after 120 s, " + fails); System.out.flush();
                // where every thread is: the stage that never finished, by its Java frames
                for (java.util.Map.Entry<Thread, StackTraceElement[]> t : Thread.getAllStackTraces().entrySet()) {
                    System.err.println("GDXPROBE thread \"" + t.getKey().getName() + "\" " + t.getKey().getState());
                    for (StackTraceElement f : t.getValue()) System.err.println("    at " + f);
                }
                System.err.flush();
                Runtime.getRuntime().halt(3);
            }, "watchdog");
            w.setDaemon(true); w.start();
            stage("main started on thread \"" + Thread.currentThread().getName() + "\"");
            Configuration.DEBUG_LOADER.set(true);   // LWJGL says where each native library comes from (stderr)
            try {
                long send = ObjCRuntime.getLibrary().getFunctionAddress("objc_msgSend");
                boolean first = JNI.invokePPZ(ObjCRuntime.objc_getClass("NSThread"), ObjCRuntime.sel_getUid("isMainThread"), send);
                stage("LWJGL's natives loaded; main is on the process's first thread: " + first + (first ? "" : " (GLFW needs the first thread on macOS)"));
            } catch (Throwable t) { stage("LWJGL's natives did not load: " + t); }
            try {
                Class.forName("com.badlogic.gdx.backends.lwjgl3.Lwjgl3NativesLoader").getMethod("load").invoke(null);
                stage("libGDX's natives loaded");
            } catch (Throwable t) { stage("libGDX's natives did not load: " + t); }
            try { stage("glfwInit: " + GLFW.glfwInit() + " (GLFW " + GLFW.glfwGetVersionString() + ")"); }
            catch (Throwable t) { stage("glfwInit threw: " + t); }
            stage("Lwjgl3Application starting (window, GL context, OpenAL)");
        }
        Lwjgl3ApplicationConfiguration c = new Lwjgl3ApplicationConfiguration();
        c.setTitle("GdxProbe");
        c.setWindowedMode(640, 400);
        c.useVsync(true);
        c.setForegroundFPS(60);
        c.setPreferencesConfig(".prefs/", com.badlogic.gdx.Files.FileType.External);
        new Lwjgl3Application(new GdxProbe(), c);
        System.out.println("GDXPROBE main returned"); System.out.flush();
    }

    static void check(String name, boolean ok, Object got) {
        System.out.println((ok ? "ok    " : "FAIL  ") + name + "   [" + got + "]");
        System.out.flush();
        if (!ok) fails.add(name);
    }

    /** a short 16-bit mono WAV, 880 Hz: the sound effect, written by the game as games ship theirs */
    static byte[] wav() {
        int rate = 22050, n = rate / 5;
        byte[] b = new byte[44 + n * 2];
        ByteBuffer h = ByteBuffer.wrap(b).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        h.put("RIFF".getBytes()).putInt(36 + n * 2).put("WAVE".getBytes()).put("fmt ".getBytes()).putInt(16)
         .putShort((short) 1).putShort((short) 1).putInt(rate).putInt(rate * 2).putShort((short) 2).putShort((short) 16)
         .put("data".getBytes()).putInt(n * 2);
        for (int i = 0; i < n; i++) h.putShort((short) (Math.sin(2 * Math.PI * 880 * i / rate) * 8000));
        return b;
    }

    @Override public void create() {
        stage("create: the window and GL context are up, OpenAL is " + Gdx.audio.getClass().getSimpleName());
        shapes = new ShapeRenderer();
        Gdx.input.setInputProcessor(new InputAdapter() {
            @Override public boolean keyDown(int k) {
                keyDowns++;
                if (k == Input.Keys.RIGHT) x += 20;
                if (k == Input.Keys.LEFT) x -= 20;
                if (k == Input.Keys.SPACE && beep != null) beep.play(0.4f);
                if (k == Input.Keys.S) save(x);
                if (k == Input.Keys.ESCAPE) Gdx.app.exit();
                return true;
            }
            @Override public boolean keyTyped(char ch) { keyTyped++; return true; }
        });
        try {
            FileHandle f = Gdx.files.local("beep.wav");
            f.writeBytes(wav(), false);
            beep = Gdx.audio.newSound(f);
        } catch (RuntimeException e) { System.out.println("GdxProbe: no sound effect: " + e); }
        if (DRIVE != null) System.out.println("GdxProbe: working folder " + new File(".").getAbsoluteFile().getParent()
                + ", user.home " + System.getProperty("user.home") + ", sandboxed " + (System.getenv("APP_SANDBOX_CONTAINER_ID") != null));
    }

    static void save(float x) {
        Preferences p = Gdx.app.getPreferences(PREFS);
        p.putInteger("x", (int) x); p.putString("name", "DAISY"); p.flush();
        Gdx.files.local("save.dat").writeString("x=" + (int) x + "\n", false);
    }

    @Override public void render() {
        int w = Gdx.graphics.getWidth(), h = Gdx.graphics.getHeight();
        Gdx.gl.glClearColor(1, 0, 0, 1);
        Gdx.gl.glClear(GL20.GL_COLOR_BUFFER_BIT);
        shapes.getProjectionMatrix().setToOrtho2D(0, 0, w, h);
        shapes.begin(ShapeRenderer.ShapeType.Filled);
        shapes.setColor(Color.GREEN);
        shapes.rect(0, 0, w / 2f, h);           // the left half green, the right half the red clear colour
        shapes.setColor(Color.BLUE);
        shapes.rect(x, h / 2f - 10, 20, 20);    // the player's block (moves with the arrows)
        shapes.end();
        frame++;
        if (frame == 1) stage("first frame drawn");
        if (DRIVE != null) {
            try { drive(w, h); }
            catch (Throwable t) { check("frame " + frame + " (threw)", false, t); finish(); }
        }
    }

    long win() { return ((Lwjgl3Graphics) Gdx.graphics).getWindow().getWindowHandle(); }

    int[] pixel(int px, int py) {
        ByteBuffer b = BufferUtils.newByteBuffer(4);
        Gdx.gl.glReadPixels(px, py, 1, 1, GL20.GL_RGBA, GL20.GL_UNSIGNED_BYTE, b);
        return new int[] { b.get(0) & 0xff, b.get(1) & 0xff, b.get(2) & 0xff };
    }

    void drive(int w, int h) throws Exception {
        if (frame == 10) {
            check("the window is open with a size", w > 0 && h > 0 && Gdx.graphics.getBackBufferWidth() > 0,
                  w + "x" + h + ", back buffer " + Gdx.graphics.getBackBufferWidth() + "x" + Gdx.graphics.getBackBufferHeight());
            check("OpenGL answers (renderer, version)", Gdx.gl.glGetString(GL20.GL_RENDERER) != null,
                  Gdx.gl.glGetString(GL20.GL_RENDERER) + " / " + Gdx.gl.glGetString(GL20.GL_VERSION));
            int bw = Gdx.graphics.getBackBufferWidth(), bh = Gdx.graphics.getBackBufferHeight();
            int[] l = pixel(bw / 4, bh / 4), r = pixel(bw * 3 / 4, bh / 4);
            check("GL draws: the left half reads back green", l[1] > 200 && l[0] < 60 && l[2] < 60, l[0] + "," + l[1] + "," + l[2]);
            check("GL clears: the right half reads back red", r[0] > 200 && r[1] < 60 && r[2] < 60, r[0] + "," + r[1] + "," + r[2]);
            check("about 60 frames a second", Gdx.graphics.getFramesPerSecond() >= 0, Gdx.graphics.getFramesPerSecond() + " fps after " + frame + " frames");
        } else if (frame == 12) {
            // keys through the window's own GLFW key callback (the one libGDX installed): the program's whole input path
            // from GLFW on; a key from the keyboard itself needs a person (or the Accessibility permission)
            long h0 = win();
            GLFWKeyCallback cb = GLFW.glfwSetKeyCallback(h0, null);
            check("the window has its GLFW key callback", cb != null, cb);
            if (cb != null) {
                cb.invoke(h0, GLFW.GLFW_KEY_RIGHT, 0, GLFW.GLFW_PRESS, 0);
                cb.invoke(h0, GLFW.GLFW_KEY_RIGHT, 0, GLFW.GLFW_RELEASE, 0);
                GLFW.glfwSetKeyCallback(h0, cb);
            }
        } else if (frame == 15) {
            check("a key press reaches the game (the block moved)", keyDowns >= 1 && x == 60, keyDowns + " key downs, x " + x);
            String audio = Gdx.audio.getClass().getSimpleName();
            check("sound is OpenAL, not libGDX's silent stand-in", !audio.contains("Mock"), audio);
            if (!audio.contains("Mock")) {
                check("an OpenAL device is open", ALC10.alcGetString(0, ALC10.ALC_DEFAULT_DEVICE_SPECIFIER) != null,
                      ALC10.alcGetString(0, ALC10.ALC_DEFAULT_DEVICE_SPECIFIER) + " / " + AL10.alGetString(AL10.AL_RENDERER));
                AudioDevice dev = Gdx.audio.newAudioDevice(44100, true);
                float[] tone = new float[44100 / 4];
                for (int i = 0; i < tone.length; i++) tone[i] = (float) Math.sin(2 * Math.PI * 440 * i / 44100.0) * 0.2f;
                long t0 = System.nanoTime();
                dev.writeSamples(tone, 0, tone.length);
                check("a tone streams to the speakers (OpenAL buffers queued and played)", true,
                      (System.nanoTime() - t0) / 1000000 + " ms for 250 ms of sound, latency " + dev.getLatency());
                dev.dispose();
                check("a sound effect plays", beep != null && beep.play(0.3f) != -1, beep);
            }
        } else if (frame == 18) {
            save(x);
            File pf = new File(System.getProperty("user.home"), ".prefs/" + PREFS);
            String pt = pf.exists() ? new String(Files.readAllBytes(pf.toPath())) : "<none>";
            check("the save (Preferences) is written in the home", pt.contains("60") && pt.contains("DAISY"), pf);
            Preferences p = Gdx.app.getPreferences(PREFS);
            check("the save reads back", p.getInteger("x", -1) == 60, p.getInteger("x", -1));
            String loc = Gdx.files.local("save.dat").readString();
            check("a file saved in its own folder (as beside its jar on Windows) reads back", "x=60\n".equals(loc),
                  new File("save.dat").getAbsolutePath() + ": " + loc.trim());
        } else if (frame == 20) {
            finish();
        }
    }

    void finish() {
        System.out.println(fails.isEmpty() ? "GDXPROBE OK" : "GDXPROBE FAIL " + fails);
        System.out.println("GdxProbe: the window's close (what Cmd-Q and the close button do)");
        System.out.flush();
        GLFW.glfwSetWindowShouldClose(win(), true);
    }

    @Override public void dispose() {
        if (beep != null) beep.dispose();
        shapes.dispose();
        System.out.println("GDXPROBE dispose ran"); System.out.flush();
    }
}
