// tests/mac64/rt: the Java test app's class: a native method in a JNI library of the app's (x86_64 in the Intel app)
public class Hello {
    static native String nat(int k);
    public static void main(String[] a) {
        System.loadLibrary("hello");
        System.out.println(nat(7));
        System.out.println("java " + System.getProperty("java.version") + " arch " + System.getProperty("os.arch"));
    }
}
