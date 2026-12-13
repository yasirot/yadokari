package org.yadokari.app32;

import android.app.Activity;
import android.os.Bundle;
import android.os.Process;
import android.util.Log;
import android.widget.TextView;

/* 32 ビットのネイティブライブラリを読み、結果を画面と logcat (タグ App32) に出す */
public class Main extends Activity {
	static {
		System.loadLibrary("app32");
	}

	static native String info();

	@Override
	protected void onCreate(Bundle b) {
		super.onCreate(b);
		StringBuilder sb = new StringBuilder();
		sb.append("is64Bit=").append(Process.is64Bit());
		sb.append(" os.arch=").append(System.getProperty("os.arch"));
		sb.append(" abi=").append(getApplicationInfo().nativeLibraryDir);
		try {
			byte[] d = java.security.MessageDigest.getInstance("SHA-256").digest("yadokari".getBytes());
			sb.append(" sha256=");
			for (int i = 0; i < 8; i++)
				sb.append(String.format("%02x", d[i] & 0xff));
		} catch (Exception e) {
			sb.append(" sha256=").append(e);
		}
		sb.append("\nnative: ").append(info());
		String s = sb.toString();
		Log.i("App32", "RESULT " + s.replace('\n', ' '));
		TextView tv = new TextView(this);
		tv.setText(s);
		tv.setTextSize(20);
		setContentView(tv);
	}
}
