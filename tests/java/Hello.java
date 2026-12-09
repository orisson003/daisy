// A Swing window with a label and a button, for java2mac's AWT route. It checks itself once its window opens:
// the window is showing, a button press reaches its listener on the event thread, and Java2D drew the panel's red
// square into the window's content. It prints one SWING line and exits 0 only if all three hold. If the window never
// opens (AppKit never started: the first-thread hang) a timer ends it with SWING TIMEOUT and exit 3.
import java.awt.*;
import java.awt.event.*;
import java.awt.image.BufferedImage;
import javax.swing.*;

public final class Hello {
    public static void main(String[] args) {
        boolean stay = args.length > 0 && args[0].equals("--stay");
        Thread watchdog = new Thread(() -> {
            try { Thread.sleep(30000); } catch (InterruptedException e) { return; }
            System.out.println("SWING TIMEOUT: the window did not open in 30 s"); System.exit(3);
        }, "watchdog");
        watchdog.setDaemon(true); watchdog.start();
        SwingUtilities.invokeLater(() -> {
            JFrame f = new JFrame("DAISY Swing test");
            JLabel label = new JLabel("not pressed");
            JButton button = new JButton("Press");
            button.addActionListener(e -> label.setText("pressed"));
            JPanel square = new JPanel() {
                @Override protected void paintComponent(Graphics g) {
                    super.paintComponent(g); g.setColor(Color.RED); g.fillRect(10, 10, 60, 60);
                }
            };
            square.setPreferredSize(new Dimension(80, 80));
            f.getContentPane().setLayout(new FlowLayout());
            f.getContentPane().add(label); f.getContentPane().add(button); f.getContentPane().add(square);
            f.setDefaultCloseOperation(JFrame.EXIT_ON_CLOSE);
            f.addWindowListener(new WindowAdapter() {
                @Override public void windowOpened(WindowEvent e) {
                    SwingUtilities.invokeLater(() -> {
                        button.doClick();
                        Container c = f.getContentPane();
                        BufferedImage img = new BufferedImage(c.getWidth(), c.getHeight(), BufferedImage.TYPE_INT_RGB);
                        Graphics2D g = img.createGraphics(); c.paint(g); g.dispose();
                        int red = 0;
                        for (int y = 0; y < img.getHeight(); y++)
                            for (int x = 0; x < img.getWidth(); x++) if ((img.getRGB(x, y) & 0xffffff) == 0xff0000) red++;
                        boolean ok = f.isShowing() && label.getText().equals("pressed") && red >= 3600;
                        System.out.println("SWING " + (ok ? "OK" : "FAIL") + " showing=" + f.isShowing() + " label=" + label.getText()
                                           + " redPixels=" + red + " lookAndFeel=" + UIManager.getLookAndFeel().getClass().getName());
                        if (!stay) System.exit(ok ? 0 : 2);
                    });
                }
            });
            f.pack(); f.setLocationRelativeTo(null); f.setVisible(true);
        });
    }
}
