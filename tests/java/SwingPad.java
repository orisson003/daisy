import java.awt.*;
import java.awt.datatransfer.*;
import java.awt.desktop.*;
import java.awt.event.*;
import java.awt.image.BufferedImage;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.*;
import java.util.List;
import javax.swing.*;

/**
 * SwingPad: a small Swing text editor, the Java route's whole-app test. File: New, Open, Save, Save As; Edit: Cut,
 * Copy, Paste, Select All; the app menu's Quit. Run by a user it is an editor. With DAISY_TEST_DRIVE naming a folder
 * (tests/java/swingapp.sh) it drives itself after the window opens: the window and its menus, typing, a keyboard
 * shortcut, fonts, the system clipboard, a file saved and read in its home, File > Save As and File > Open through the
 * system's panels (the converted app's helper answers them: save into that folder, cancel the open), java.awt.FileDialog,
 * and last the Quit command, which ends it through its quit handler. Each check prints "ok" or "FAIL" with what it saw;
 * the last lines are "SWINGAPP OK" or "SWINGAPP FAIL [...]", then the quit handler's and the shutdown hook's.
 */
public class SwingPad {
    static JFrame frame;
    static JTextArea area;
    static JMenuItem openItem, saveAsItem, copyItem, pasteItem;
    static File current;
    static volatile int lastChooser = -99;
    static volatile String lastError;
    static final String DRIVE = System.getenv("DAISY_TEST_DRIVE");
    static final List<String> fails = Collections.synchronizedList(new ArrayList<>());

    public static void main(String[] args) throws Exception {
        System.setProperty("apple.laf.useScreenMenuBar", "true");
        Runtime.getRuntime().addShutdownHook(new Thread(() -> { System.out.println("SWINGAPP exit: shutdown hooks ran"); System.out.flush(); }));
        if (Desktop.isDesktopSupported() && Desktop.getDesktop().isSupported(Desktop.Action.APP_QUIT_HANDLER))
            Desktop.getDesktop().setQuitHandler((QuitEvent e, QuitResponse r) -> {
                System.out.println("SWINGAPP quit handler ran (the app menu's Quit, Cmd-Q)"); System.out.flush();
                r.performQuit();
            });
        if (DRIVE != null) {
            Thread w = new Thread(() -> {
                try { Thread.sleep(120000); } catch (InterruptedException x) { return; }
                System.out.println("SWINGAPP TIMEOUT after 120 s, " + fails); System.out.flush();
                Runtime.getRuntime().halt(3);
            }, "watchdog");
            w.setDaemon(true); w.start();
        }
        SwingUtilities.invokeAndWait(SwingPad::build);
    }

    static JMenuItem item(String text, int key, int mods, ActionListener a) {
        JMenuItem i = new JMenuItem(text);
        i.setAccelerator(KeyStroke.getKeyStroke(key, mods));
        i.addActionListener(a);
        return i;
    }

    static void build() {
        frame = new JFrame("SwingPad");
        area = new JTextArea(20, 60);
        area.setFont(new Font(Font.MONOSPACED, Font.PLAIN, 13));
        frame.add(new JScrollPane(area));
        int m = Toolkit.getDefaultToolkit().getMenuShortcutKeyMaskEx();
        JMenuBar mb = new JMenuBar();
        JMenu file = new JMenu("File"), edit = new JMenu("Edit");
        file.add(item("New", KeyEvent.VK_N, m, e -> { area.setText(""); current = null; frame.setTitle("SwingPad"); }));
        openItem = item("Open...", KeyEvent.VK_O, m, e -> open());
        file.add(openItem);
        file.add(item("Save", KeyEvent.VK_S, m, e -> save(false)));
        saveAsItem = item("Save As...", KeyEvent.VK_S, m | InputEvent.SHIFT_DOWN_MASK, e -> save(true));
        file.add(saveAsItem);
        edit.add(item("Cut", KeyEvent.VK_X, m, e -> area.cut()));
        copyItem = item("Copy", KeyEvent.VK_C, m, e -> area.copy());
        edit.add(copyItem);
        pasteItem = item("Paste", KeyEvent.VK_V, m, e -> area.paste());
        edit.add(pasteItem);
        edit.add(item("Select All", KeyEvent.VK_A, m, e -> area.selectAll()));
        mb.add(file);
        mb.add(edit);
        frame.setJMenuBar(mb);
        frame.setDefaultCloseOperation(JFrame.EXIT_ON_CLOSE);
        frame.pack();
        frame.setLocationByPlatform(true);
        if (DRIVE != null)
            frame.addWindowListener(new WindowAdapter() {
                @Override public void windowOpened(WindowEvent e) { new Thread(SwingPad::drive, "drive").start(); }
            });
        frame.setVisible(true);
    }

    static void open() {
        JFileChooser fc = new JFileChooser();
        if (current != null && current.getParentFile() != null) fc.setCurrentDirectory(current.getParentFile());
        int r = fc.showOpenDialog(frame);
        lastChooser = r;
        if (r == JFileChooser.APPROVE_OPTION) load(fc.getSelectedFile());
    }

    static void save(boolean as) {
        if (!as && current != null) { write(current); return; }
        JFileChooser fc = new JFileChooser();
        fc.setSelectedFile(current != null ? current : new File("Untitled.txt"));
        int r = fc.showSaveDialog(frame);
        lastChooser = r;
        if (r == JFileChooser.APPROVE_OPTION) { current = fc.getSelectedFile(); write(current); }
    }

    static void write(File f) {
        try {
            Files.write(f.toPath(), area.getText().getBytes(StandardCharsets.UTF_8));
            frame.setTitle("SwingPad - " + f.getName());
            lastError = null;
        } catch (IOException | RuntimeException x) { problem("Could not save " + f + ": " + x); }
    }

    static void load(File f) {
        try {
            area.setText(new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8));
            current = f;
            frame.setTitle("SwingPad - " + f.getName());
            lastError = null;
        } catch (IOException | RuntimeException x) { problem("Could not open " + f + ": " + x); }
    }

    static void problem(String s) {
        lastError = s;
        if (DRIVE == null) JOptionPane.showMessageDialog(frame, s, "SwingPad", JOptionPane.ERROR_MESSAGE);
        else System.out.println("SwingPad: " + s);
    }

    // ---- the test drive ----
    static void check(String name, boolean ok, Object got) {
        System.out.println((ok ? "ok    " : "FAIL  ") + name + "   [" + got + "]");
        System.out.flush();
        if (!ok) fails.add(name);
    }

    interface Step { void run() throws Exception; }

    static void ui(String name, Step s) {
        try {
            SwingUtilities.invokeAndWait(() -> {
                try { s.run(); } catch (Exception x) { throw new RuntimeException(x); }
            });
        } catch (Exception x) {
            Throwable c = x;
            while (c.getCause() != null) c = c.getCause();
            check(name + " (threw)", false, c);
        }
    }

    static String read(File f) {
        try { return new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8); } catch (IOException | RuntimeException x) { return "<" + x + ">"; }
    }

    static int dark(BufferedImage im) {
        int n = 0;
        for (int y = 0; y < im.getHeight(); y++)
            for (int x = 0; x < im.getWidth(); x++)
                if ((im.getRGB(x, y) & 0xff) < 128) n++;
        return n;
    }

    static boolean same(File a, File b) {
        try { return a != null && b != null && a.getCanonicalFile().equals(b.getCanonicalFile()); } catch (IOException x) { return false; }
    }

    static void drive() {
        final String typed = "Hello DAISY, ünïcödé €";
        final String expected = typed + " pasted";
        String home = System.getProperty("user.home");
        System.out.println("SwingPad: user.home " + home + ", working folder " + System.getProperty("user.dir")
                           + ", sandboxed " + (System.getenv("APP_SANDBOX_CONTAINER_ID") != null));
        try { Thread.sleep(500); } catch (InterruptedException x) { return; }

        ui("window", () -> {
            check("the window shows", frame.isShowing(), frame.getBounds());
            check("the menu bar holds File and Edit", frame.getJMenuBar().getMenuCount() == 2, frame.getJMenuBar().getMenuCount());
            String laf = UIManager.getLookAndFeel().getName();
            check("the look and feel is the Mac's own", laf.contains("Mac"), laf);
            check("Swing's own strings come from its resource bundles",
                  UIManager.getString("FileChooser.saveButtonText") != null && UIManager.getString("OptionPane.okButtonText") != null,
                  UIManager.getString("FileChooser.saveButtonText") + " / " + UIManager.getString("OptionPane.okButtonText"));
            check("the program starts in its own folder (its DAISY folder's data)", new File("SwingPad.jar").exists(), System.getProperty("user.dir"));
        });

        ui("typing", () -> {
            area.requestFocusInWindow();
            area.setText("");
            long t = System.currentTimeMillis();
            for (char c : typed.toCharArray())
                area.dispatchEvent(new KeyEvent(area, KeyEvent.KEY_TYPED, t, 0, KeyEvent.VK_UNDEFINED, c));
        });
        ui("typing", () -> check("typed keys reach the text area", area.getText().equals(typed), area.getText()));
        ui("shortcut", () -> {
            area.select(0, 0);
            int m = Toolkit.getDefaultToolkit().getMenuShortcutKeyMaskEx();
            area.dispatchEvent(new KeyEvent(area, KeyEvent.KEY_PRESSED, System.currentTimeMillis(), m, KeyEvent.VK_A, 'a'));
            check("Cmd-A in the text area selects all of it (the Mac key bindings)",
                  area.getSelectionStart() == 0 && area.getSelectionEnd() == typed.length(), area.getSelectionStart() + ".." + area.getSelectionEnd());
        });

        ui("fonts", () -> {
            String[] fams = GraphicsEnvironment.getLocalGraphicsEnvironment().getAvailableFontFamilyNames();
            check("the system's fonts are listed", fams.length > 20, fams.length + " families");
            Font f = new Font(Font.SANS_SERIF, Font.PLAIN, 28);
            BufferedImage im = new BufferedImage(320, 60, BufferedImage.TYPE_INT_RGB);
            Graphics2D g = im.createGraphics();
            g.setColor(Color.WHITE); g.fillRect(0, 0, 320, 60);
            g.setColor(Color.BLACK);
            g.setRenderingHint(RenderingHints.KEY_TEXT_ANTIALIASING, RenderingHints.VALUE_TEXT_ANTIALIAS_ON);
            g.setFont(f); g.drawString("Hello é €", 10, 40); g.dispose();
            int d = dark(im);
            check("text is drawn in a system font", d > 100, d + " dark pixels, " + f.getFontName());
            check("the font has every typed character", f.canDisplayUpTo(typed) == -1, f.canDisplayUpTo(typed));
            Component c = frame.getContentPane();
            BufferedImage fi = new BufferedImage(Math.max(1, c.getWidth()), Math.max(1, c.getHeight()), BufferedImage.TYPE_INT_RGB);
            Graphics2D fg = fi.createGraphics(); c.paint(fg); fg.dispose();
            int fd = dark(fi);
            check("the editor paints its text", fd > 50, fd + " dark pixels");
        });

        ui("copy", () -> { area.selectAll(); copyItem.doClick(); });
        try {
            Clipboard cb = Toolkit.getDefaultToolkit().getSystemClipboard();
            Object got = cb.getData(DataFlavor.stringFlavor);
            check("Edit > Copy puts the text on the system clipboard", typed.equals(got), got);
            cb.setContents(new StringSelection(" pasted"), null);
        } catch (Exception | LinkageError x) { check("the system clipboard (threw)", false, x); }
        ui("paste", () -> { area.setCaretPosition(area.getDocument().getLength()); pasteItem.doClick(); });
        ui("paste", () -> check("Edit > Paste takes the system clipboard's text", area.getText().equals(expected), area.getText()));

        File hf = new File(home, "SwingPad-test.txt");
        ui("home save", () -> write(hf));
        String back = read(hf);
        check("a file saved in the program's home reads back", expected.equals(back), back + (lastError != null ? " / " + lastError : ""));
        hf.delete();

        File pf = new File(DRIVE, "panel-save.txt");
        ui("save as", () -> { current = null; saveAsItem.doClick(); });
        check("File > Save As: the system save panel answers approve, on the file it named",
              lastChooser == JFileChooser.APPROVE_OPTION && same(current, pf), lastChooser + " " + current);
        check("the file saved through the panel holds the text", expected.equals(read(pf)), read(pf) + (lastError != null ? " / " + lastError : ""));
        String pa = System.getProperty("daisy.drive.panelAnswer");
        if (pa == null) check("the system save panel answered (the chooser on the system's panels)", false, "no answer recorded");
        else if (same(new File(pa), pf)) check("the system save panel's own answer is the file it was pointed at", true, pa);
        else System.out.println("UNKNOWN the system save panel's own OK on the file named by code: it answered " + pa
                                + " (macOS 27's panel is remote and takes a folder and name only from a person's click)");
        ui("save", () -> { area.append("!"); lastChooser = -99; JMenuItem s = (JMenuItem) frame.getJMenuBar().getMenu(0).getMenuComponent(2); s.doClick(); });
        check("File > Save writes the same file again, no panel", lastChooser == -99 && (expected + "!").equals(read(pf)), lastChooser + " " + read(pf));

        ui("open", () -> { area.setText(""); openItem.doClick(); });
        check("File > Open: the system open panel, cancelled, answers cancel and changes nothing",
              lastChooser == JFileChooser.CANCEL_OPTION && area.getText().isEmpty(), lastChooser + " [" + area.getText() + "]");
        ui("reopen", () -> load(pf));
        ui("reopen", () -> check("the saved file opens back into the editor", area.getText().equals(expected + "!"), area.getText()));

        final String[] fd = {"unset"};
        ui("FileDialog", () -> {
            FileDialog d = new FileDialog(frame, "Open", FileDialog.LOAD);
            d.setVisible(true);
            fd[0] = d.getFile();
            d.dispose();
        });
        check("java.awt.FileDialog shows the system panel and returns on cancel", fd[0] == null, fd[0]);

        System.out.println(fails.isEmpty() ? "SWINGAPP OK" : "SWINGAPP FAIL " + fails);
        System.out.flush();
        try { new File(home, "daisy-drive-quit").createNewFile(); }
        catch (IOException x) { System.out.println("SwingPad: could not ask for Quit: " + x); System.exit(4); }
    }
}
