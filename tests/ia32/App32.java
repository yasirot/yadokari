import java.io.FileWriter;

/* app_process32 で動かし、結果をファイルに書いて 7 で終わる (tests/ia32/app32.sh) */
public class App32 {
	public static void main(String[] a) throws Exception {
		StringBuilder sb = new StringBuilder();
		Object rt = Class.forName("dalvik.system.VMRuntime").getMethod("getRuntime").invoke(null);
		boolean is64 = (Boolean) rt.getClass().getMethod("is64Bit").invoke(rt);
		sb.append("os.arch=").append(System.getProperty("os.arch"));
		sb.append(" ptr=").append(is64 ? 64 : 32);
		byte[] d = java.security.MessageDigest.getInstance("SHA-256").digest("yadokari".getBytes());
		sb.append(" sha256=");
		for (int i = 0; i < 8; i++)
			sb.append(String.format("%02x", d[i] & 0xff));
		final int[] box = new int[1];
		Thread t = new Thread(new Runnable() {
			public void run() {
				box[0] = 42;
			}
		});
		t.start();
		t.join();
		sb.append(" thread=").append(box[0]);
		Class<?> sp = Class.forName("android.os.SystemProperties");
		sb.append(" sdk=").append(sp.getMethod("get", String.class, String.class).invoke(null, "ro.build.version.sdk", "?"));
		sb.append("\n");
		FileWriter w = new FileWriter("/data/local/tmp/host/app32.out");
		w.write(sb.toString());
		w.close();
		System.exit(7);
	}
}