// The load on every echo server: `load <port> <connections> <seconds>`. Each connection
// sends 64 bytes, waits for them back, and repeats.
package main

import (
	"fmt"
	"io"
	"net"
	"os"
	"slices"
	"strconv"
	"sync"
	"sync/atomic"
	"time"
)

const size = 64

// A connection the server has answered: under a burst the system drops some that the client
// believes are open.
func connect(address string) (net.Conn, error) {
	conn, err := net.DialTimeout("tcp", address, time.Second)
	if err != nil {
		return nil, err
	}
	// Closed with a reset, so that a run leaves no port in TIME_WAIT.
	conn.(*net.TCPConn).SetLinger(0)
	message := make([]byte, size)
	conn.SetDeadline(time.Now().Add(time.Second))
	if _, err = conn.Write(message); err == nil {
		_, err = io.ReadFull(conn, message)
	}
	if err != nil {
		conn.Close()
		return nil, err
	}
	conn.SetDeadline(time.Time{})
	return conn, nil
}

func main() {
	address := "127.0.0.1:" + os.Args[1]
	count, _ := strconv.Atoi(os.Args[2])
	seconds, _ := strconv.Atoi(os.Args[3])

	// A few at a time: the listen backlog is small.
	conns := make([]net.Conn, count)
	gate := make(chan struct{}, 64)
	var dialled sync.WaitGroup
	for i := range conns {
		gate <- struct{}{}
		dialled.Add(1)
		go func() {
			defer dialled.Done()
			defer func() { <-gate }()
			var err error
			for attempt := 0; attempt < 100; attempt++ {
				if conns[i], err = connect(address); err == nil {
					return
				}
				time.Sleep(20 * time.Millisecond)
			}
			fmt.Fprintln(os.Stderr, "dial:", err)
			os.Exit(1)
		}()
	}
	dialled.Wait()

	var measuring, stop atomic.Bool
	var total atomic.Int64
	samples := make([][]int64, count)
	var finished sync.WaitGroup
	for i, conn := range conns {
		finished.Add(1)
		go func() {
			defer finished.Done()
			message := make([]byte, size)
			for !stop.Load() {
				start := time.Now()
				if _, err := conn.Write(message); err != nil {
					fmt.Fprintln(os.Stderr, "write:", err)
					os.Exit(1)
				}
				if _, err := io.ReadFull(conn, message); err != nil {
					fmt.Fprintln(os.Stderr, "read:", err)
					os.Exit(1)
				}
				if measuring.Load() {
					total.Add(1)
					samples[i] = append(samples[i], int64(time.Since(start)))
				}
			}
		}()
	}
	time.Sleep(time.Second) // warm up
	// The server's CPU time is read here and again at `loaded`.
	fmt.Println("measuring: 1")
	var line string
	fmt.Scanln(&line)
	measuring.Store(true)
	start := time.Now()
	time.Sleep(time.Duration(seconds) * time.Second)
	measuring.Store(false)
	elapsed := time.Since(start)
	// The server's memory is read while every connection is still open.
	fmt.Printf("requests_per_second: %.0f\n", float64(total.Load())/elapsed.Seconds())
	fmt.Println("loaded: 1")
	fmt.Scanln(&line)
	stop.Store(true)
	finished.Wait()
	for _, conn := range conns {
		conn.Close()
	}
	var all []int64
	for _, s := range samples {
		all = append(all, s...)
	}
	slices.Sort(all)
	fmt.Printf("p50_us: %.1f\n", float64(all[len(all)/2])/1000)
	fmt.Printf("p99_us: %.1f\n", float64(all[len(all)*99/100])/1000)
}
