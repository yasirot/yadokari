/* 32 ビットの ART の暗黙の null チェック (SIGSEGV → NullPointerException) を JIT / AOT のコードで何度も起こす */
public class Npe {
	static int f(String s) {
		return s.length();
	}

	public static void main(String[] a) {
		int caught = 0, sum = 0;
		String[] v = {"abc", null, "de"};
		for (int i = 0; i < 300000; i++) {
			try {
				sum += f(v[i % 3]);
			} catch (NullPointerException e) {
				caught++;
			}
		}
		System.out.println("caught=" + caught + " sum=" + sum);
	}
}