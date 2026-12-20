// A genuine JVM crash (Unsafe read of an unmapped address) after DELAY
// seconds: java CrashLate DELAY. A negative DELAY exits normally (the test's
// "does the JVM run at all" check). Used by java_crash_report_test.cmake.
public class CrashLate {
    public static void main(String[] a) throws Exception {
        if (Double.parseDouble(a[0]) < 0) {
            System.out.println("ok");
            return;
        }
        Thread.sleep((long) (Double.parseDouble(a[0]) * 1000));
        java.lang.reflect.Field f = sun.misc.Unsafe.class.getDeclaredField("theUnsafe");
        f.setAccessible(true);
        sun.misc.Unsafe u = (sun.misc.Unsafe) f.get(null);
        System.out.println("reading unmapped address");
        System.out.flush();
        System.out.println(u.getLong(0x7ead00001000L));
    }
}
