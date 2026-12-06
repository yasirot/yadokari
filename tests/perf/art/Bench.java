// ART のインタプリタ、AOT、JIT を比べる小さなベンチマーク。各項目の ms を出す
import java.util.ArrayList;
import java.util.HashMap;

public class Bench {
    static int fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

    static int sieve(int n) {
        boolean[] c = new boolean[n + 1];
        int k = 0;
        for (int i = 2; i <= n; i++) {
            if (c[i]) continue;
            k++;
            for (long j = (long) i * i; j <= n; j += i) c[(int) j] = true;
        }
        return k;
    }

    static double nbody(int steps) {
        double[] x = {0, 1, 2, 3, 4}, v = {0, 0.1, 0.2, 0.3, 0.4};
        for (int s = 0; s < steps; s++)
            for (int i = 0; i < 5; i++)
                for (int j = 0; j < 5; j++)
                    if (i != j) {
                        double d = x[j] - x[i];
                        v[i] += d / (Math.abs(d * d * d) + 0.01) * 1e-3;
                    }
        double e = 0;
        for (int i = 0; i < 5; i++) e += v[i] * v[i];
        return e;
    }

    static long objects(int n) {
        HashMap<Integer, ArrayList<String>> m = new HashMap<>();
        for (int i = 0; i < n; i++) {
            ArrayList<String> l = m.get(i % 1000);
            if (l == null) m.put(i % 1000, l = new ArrayList<>());
            l.add(Integer.toString(i));
        }
        long t = 0;
        for (ArrayList<String> l : m.values()) for (String s : l) t += s.length();
        return t;
    }

    static long strings(int n) {
        StringBuilder b = new StringBuilder();
        long t = 0;
        for (int i = 0; i < n; i++) {
            b.setLength(0);
            b.append("item").append(i).append(':').append(i * 31);
            t += b.toString().hashCode();
        }
        return t;
    }

    interface Op { int run(int a); }

    static int virt(int n) {
        Op[] ops = {new Op() { public int run(int a) { return a + 1; } }, new Op() { public int run(int a) { return a * 3; } }, new Op() { public int run(int a) { return a ^ 0x55; } }};
        int a = 0;
        for (int i = 0; i < n; i++) a = ops[i % 3].run(a);
        return a;
    }

    static void time(String name, Runnable r) {
        long t0 = System.nanoTime();
        r.run();
        System.out.println(name + " " + (System.nanoTime() - t0) / 1000000 + " ms");
    }

    static volatile long sink;

    public static void main(String[] args) {
        int rounds = args.length > 0 ? Integer.parseInt(args[0]) : 1;
        for (int r = 0; r < rounds; r++) {
            System.out.println("round " + r);
            time("fib", new Runnable() { public void run() { sink = fib(27); } });
            time("sieve", new Runnable() { public void run() { sink = sieve(5000000); } });
            time("nbody", new Runnable() { public void run() { sink = (long) nbody(300000); } });
            time("objects", new Runnable() { public void run() { sink = objects(300000); } });
            time("strings", new Runnable() { public void run() { sink = strings(300000); } });
            time("virtual", new Runnable() { public void run() { sink = virt(5000000); } });
        }
    }
}

