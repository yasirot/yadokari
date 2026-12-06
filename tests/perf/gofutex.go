// ゴルーチンとチャネルの往復、sync.Mutex の取り合い、time.Sleep (Go のランタイムの futex の道)
package main

import (
	"fmt"
	"runtime"
	"sync"
	"time"
)

func main() {
	fmt.Println("GOMAXPROCS", runtime.GOMAXPROCS(0))
	// チャネルの往復
	a, b := make(chan int), make(chan int)
	go func() {
		for v := range a {
			b <- v + 1
		}
		close(b)
	}()
	t0 := time.Now()
	n := 200000
	for i := 0; i < n; i++ {
		a <- i
		if <-b != i+1 {
			panic("bad")
		}
	}
	close(a)
	fmt.Printf("chan ping-pong %.2f µs/回\n", float64(time.Since(t0).Microseconds())/float64(n))
	// Mutex の取り合い (8 ゴルーチン)
	var mu sync.Mutex
	var wg sync.WaitGroup
	cnt := 0
	t0 = time.Now()
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 100000; i++ {
				mu.Lock()
				cnt++
				mu.Unlock()
			}
		}()
	}
	wg.Wait()
	fmt.Printf("mutex 8x100000 %d in %v\n", cnt, time.Since(t0))
	// Sleep の正確さ
	t0 = time.Now()
	for i := 0; i < 20; i++ {
		time.Sleep(5 * time.Millisecond)
	}
	fmt.Printf("sleep 20x5ms %v\n", time.Since(t0))
}
