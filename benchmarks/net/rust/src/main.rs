// The Tokio arm of prismio/tasks.psm: a multi-thread runtime with one worker, so
// that tasks run on a thread other than the one spawning them, as they do in
// Prismio. `switch` is yield_now, a yield rather than a pause(0): Tokio's timer
// has millisecond granularity.
use std::env;
use std::time::{Duration, Instant};
use tokio::task::{yield_now, JoinSet};
use tokio::time::sleep;

async fn child(value: i32) -> i32 {
    if value < 0 {
        sleep(Duration::from_millis(1)).await;
    }
    value + 1
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 3 {
        std::process::exit(2);
    }
    let n: usize = args[2].parse().unwrap_or(0);
    let m: usize = args.get(3).and_then(|a| a.parse().ok()).unwrap_or(0);
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(1)
        .enable_time()
        .build()
        .expect("runtime");
    let mut count = n;
    let start = Instant::now();
    runtime.block_on(async {
        let mut tasks = JoinSet::new();
        match args[1].as_str() {
            "spawn" => {
                for i in 0..n {
                    tasks.spawn(async move {
                        std::hint::black_box(i);
                    });
                }
            }
            "switch" => {
                count = n * m;
                for _ in 0..n {
                    tasks.spawn(async move {
                        for _ in 0..m {
                            yield_now().await;
                        }
                    });
                }
            }
            "await" => {
                tasks.spawn(async move {
                    let mut total = 0;
                    for _ in 0..n {
                        total = child(total).await;
                    }
                    println!("answer: {total}");
                });
            }
            "hold" => {
                for _ in 0..n {
                    tasks.spawn(sleep(Duration::from_millis(m as u64)));
                }
            }
            _ => std::process::exit(2),
        }
        while tasks.join_next().await.is_some() {}
    });
    let elapsed = start.elapsed().as_nanos();
    println!("count: {count}");
    println!("elapsed_ns: {elapsed}");
}
