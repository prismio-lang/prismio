// The Go arm of prismio/tasks.psm. GOMAXPROCS is 1 unless the environment says
// otherwise. `switch` is runtime.Gosched, a yield: Go has no zero-length timer
// that gives the thread away, so it is cheaper than a pause(0) by design.
package main

import (
	"fmt"
	"os"
	"runtime"
	"strconv"
	"sync"
	"time"
)

//go:noinline
func child(value int) int {
	if value < 0 {
		time.Sleep(time.Millisecond)
	}
	return value + 1
}

func main() {
	if len(os.Args) < 3 {
		os.Exit(2)
	}
	if os.Getenv("GOMAXPROCS") == "" {
		runtime.GOMAXPROCS(1)
	}
	workload := os.Args[1]
	n, _ := strconv.Atoi(os.Args[2])
	m := 0
	if len(os.Args) > 3 {
		m, _ = strconv.Atoi(os.Args[3])
	}
	count := n
	var group sync.WaitGroup
	start := time.Now()
	switch workload {
	case "spawn":
		group.Add(n)
		for i := 0; i < n; i++ {
			go func(int) { group.Done() }(i)
		}
	case "switch":
		count = n * m
		group.Add(n)
		for i := 0; i < n; i++ {
			go func() {
				for k := 0; k < m; k++ {
					runtime.Gosched()
				}
				group.Done()
			}()
		}
	case "await":
		// A child call is an ordinary call here: the stack is already the task's.
		group.Add(1)
		go func() {
			total := 0
			for k := 0; k < n; k++ {
				total = child(total)
			}
			fmt.Println("answer:", total)
			group.Done()
		}()
	case "hold":
		group.Add(n)
		for i := 0; i < n; i++ {
			go func() {
				time.Sleep(time.Duration(m) * time.Millisecond)
				group.Done()
			}()
		}
	default:
		os.Exit(2)
	}
	group.Wait()
	elapsed := time.Since(start).Nanoseconds()
	fmt.Println("count:", count)
	fmt.Println("elapsed_ns:", elapsed)
}
