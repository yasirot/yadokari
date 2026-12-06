// os/exec を続けて動かす (vfork の確かめと測り。tests/perf/spawnbench.sh が使う)。goexec [回数]
package main

import (
	"fmt"
	"os"
	"os/exec"
	"strconv"
	"time"
)

func main() {
	n := 100
	if len(os.Args) > 1 {
		n, _ = strconv.Atoi(os.Args[1])
	}
	if err := exec.Command("/nonexistent/x").Run(); err == nil {
		fmt.Println("NG 無いパスが動いた")
	} else {
		fmt.Println("OK 無いパス:", err)
	}
	out, err := exec.Command("/bin/sh", "-c", "echo $$; exit 7").Output()
	if ee, ok := err.(*exec.ExitError); ok && ee.ExitCode() == 7 && len(out) > 0 {
		fmt.Println("OK 終了コード 7、出力", string(out[:len(out)-1]))
	} else {
		fmt.Println("NG", err, string(out))
	}
	t0 := time.Now()
	for i := 0; i < n; i++ {
		if err := exec.Command("/bin/true").Run(); err != nil {
			fmt.Println("NG", err)
			os.Exit(1)
		}
	}
	fmt.Printf("go os/exec /bin/true  %d µs/回\n", time.Since(t0).Microseconds()/int64(n))
}
