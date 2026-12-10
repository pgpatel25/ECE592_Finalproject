use std::{
    error::Error,
    mem::size_of,
    sync::{
        Arc,
        atomic::{AtomicU64, Ordering},
    },
    thread,
    time::Duration,
};
use tokio::{
    runtime::Builder,
    sync::{Mutex, Semaphore, mpsc, oneshot, watch},
};

type Result<T> = std::result::Result<T, Box<dyn Error + Send + Sync>>;

// Same 16-byte event envelope as dlb_event_t. Channel bookkeeping, queue
// allocations, and timing arrays are additional memory, as in the C baseline.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
struct Event {
    sequence: u64,
    workload: u16,
    reserved: [u8; 6],
}
const _: () = assert!(size_of::<Event>() == 16);

#[derive(Clone, Copy)]
struct Config {
    events: usize,
    workers: usize,
    window: usize,
    sequence_numbers: usize,
    queue_depth: usize,
}
impl Config {
    fn parse() -> Result<Option<Self>> {
        let mut c = Self {
            events: 100_000,
            workers: 4,
            window: 256,
            sequence_numbers: 64,
            queue_depth: 128,
        };
        let mut args = std::env::args().skip(1);
        while let Some(flag) = args.next() {
            if flag == "-h" || flag == "--help" {
                println!(
                    "Usage: tokio_bench [options]\n\
                    -n, --events N          Event count (100000)\n\
                    -w, --workers N         Pinned worker threads (4; range 1..64)\n\
                    --window N              Admission window (256)\n\
                    --sequence-numbers N    Outstanding ordered contexts (64)\n\
                    --queue-depth N         Directed consumer channel depth (128)\n\
                    --payload-size N        Event envelope bytes (16; only 16 supported)\n\
                    --ordering MODE         Delivery ordering (ordered; only ordered supported)"
                );
                return Ok(None);
            }
            let value = args
                .next()
                .ok_or_else(|| format!("Missing value for {flag}"))?;
            match flag.as_str() {
                "-n" | "--events" => c.events = value.parse()?,
                "-w" | "--workers" => c.workers = value.parse()?,
                "--window" => c.window = value.parse()?,
                "--sequence-numbers" => c.sequence_numbers = value.parse()?,
                "--queue-depth" => c.queue_depth = value.parse()?,
                "--payload-size" if value == "16" => (),
                "--ordering" if value == "ordered" => (),
                _ => return Err(format!("Unsupported argument: {flag} {value}; see --help").into()),
            }
        }
        if c.events == 0
            || !(1..=64).contains(&c.workers)
            || c.window == 0
            || c.sequence_numbers == 0
            || c.queue_depth == 0
            || c.window > Semaphore::MAX_PERMITS
            || c.sequence_numbers > Semaphore::MAX_PERMITS
            || c.queue_depth > Semaphore::MAX_PERMITS
        {
            return Err(
                "Counts/depths must be positive and supported; workers must be 1..64".into(),
            );
        }
        Ok(Some(c))
    }
}
fn now_ns() -> u64 {
    // Identical clock to the C benchmark; no TSC frequency conversion.
    unsafe {
        let mut t: libc::timespec = std::mem::zeroed();
        assert_eq!(libc::clock_gettime(libc::CLOCK_MONOTONIC_RAW, &mut t), 0);
        t.tv_sec as u64 * 1_000_000_000 + t.tv_nsec as u64
    }
}
fn allowed_cpus() -> Result<Vec<usize>> {
    unsafe {
        let mut set: libc::cpu_set_t = std::mem::zeroed();
        if libc::sched_getaffinity(0, size_of::<libc::cpu_set_t>(), &mut set) != 0 {
            return Err(std::io::Error::last_os_error().into());
        }
        Ok((0..libc::CPU_SETSIZE as usize)
            .filter(|&c| libc::CPU_ISSET(c, &set))
            .collect())
    }
}
fn pin(cpu: usize) -> Result<()> {
    unsafe {
        let mut set: libc::cpu_set_t = std::mem::zeroed();
        libc::CPU_ZERO(&mut set);
        libc::CPU_SET(cpu, &mut set);
        if libc::sched_setaffinity(0, size_of::<libc::cpu_set_t>(), &set) != 0 {
            return Err(std::io::Error::last_os_error().into());
        }
    }
    Ok(())
}
fn workload(seq: u64) -> u16 {
    if seq.is_multiple_of(8) {
        2048
    } else {
        1 + (seq.wrapping_mul(17) % 16) as u16
    }
}
fn hash(event: Event) -> u64 {
    let mut h = event.sequence.wrapping_add(1);
    for _ in 0..u32::from(event.workload) * 64 {
        h ^= h >> 12;
        h ^= h << 25;
        h ^= h >> 27;
        h = h.wrapping_mul(2_685_821_657_736_338_717);
    }
    h
}
fn samples(n: usize) -> Arc<Vec<AtomicU64>> {
    Arc::new((0..n).map(|_| AtomicU64::new(0)).collect())
}
async fn reorder(
    mut rx: mpsc::Receiver<Event>,
    tx: mpsc::Sender<Event>,
    slots: Arc<Semaphore>,
    c: Config,
) -> Result<()> {
    // Bounded ring: at most `window` admitted events, each sequence unique.
    let mut pending = vec![None; c.window];
    let mut next = 0usize;
    while let Some(event) = rx.recv().await {
        let seq = usize::try_from(event.sequence)?;
        if seq < next || seq >= c.events || seq - next >= c.window {
            return Err("Reorder sequence outside active window".into());
        }
        let slot = &mut pending[seq % c.window];
        if slot.replace(event).is_some() {
            return Err("Duplicate sequence".into());
        }
        while let Some(event) = pending[next % c.window].take() {
            if event.sequence != next as u64 {
                return Err("Reorder slot collision".into());
            }
            tx.send(event).await?;
            // Equivalent to releasing an ORDERED context once forwarded.
            slots.add_permits(1);
            next += 1;
        }
    }
    if next != c.events {
        return Err(format!("Reordered {next}/{} events", c.events).into());
    }
    Ok(())
}
struct Measurements {
    latency: Vec<u64>,
    end: u64,
}
async fn consume(
    mut rx: mpsc::Receiver<Event>,
    admission: Arc<Semaphore>,
    sent: Arc<Vec<AtomicU64>>,
    c: Config,
) -> Result<Measurements> {
    let mut latency = Vec::with_capacity(c.events);
    let mut end = 0;
    while let Some(event) = rx.recv().await {
        let received = now_ns();
        let expected = latency.len();
        // Always active in release mode. Verify downstream of reordering.
        if expected >= c.events
            || event.sequence != expected as u64
            || event.workload != workload(expected as u64)
        {
            return Err(format!("ORDER ASSERTION: expected {expected}, got {event:?}").into());
        }
        latency.push(received - sent[expected].load(Ordering::Acquire));
        admission.add_permits(1);
        end = received;
    }
    if latency.len() != c.events {
        return Err("Consumer event count mismatch".into());
    }
    Ok(Measurements { latency, end })
}
fn run(c: Config) -> Result<()> {
    let cpus = allowed_cpus()?;
    if cpus.len() < c.workers + 2 {
        return Err(format!("Need {} allowed CPUs", c.workers + 2).into());
    }
    let admission = Arc::new(Semaphore::new(c.window));
    let slots = Arc::new(Semaphore::new(c.sequence_numbers));
    let sent = samples(c.events);
    let completed = samples(c.events);
    let (input_tx, input_rx) = mpsc::channel::<Event>(c.window);
    let input_rx = Arc::new(Mutex::new(input_rx));
    let (completion_tx, completion_rx) = mpsc::channel::<Event>(c.window);
    let (directed_tx, directed_rx) = mpsc::channel::<Event>(c.queue_depth);
    let (start_tx, start_rx) = watch::channel(false);
    let (ready_tx, ready_rx) = std::sync::mpsc::channel::<()>();
    let (result_tx, result_rx) = oneshot::channel::<Result<Measurements>>();
    let mut workers = Vec::new();
    for &cpu in cpus.iter().skip(1).take(c.workers) {
        let (rx, tx, slots, completed) = (
            input_rx.clone(),
            completion_tx.clone(),
            slots.clone(),
            completed.clone(),
        );
        let (ready, mut start) = (ready_tx.clone(), start_rx.clone());
        workers.push(thread::spawn(move || -> Result<(usize, u64)> {
            pin(cpu)?;
            let rt = Builder::new_current_thread().enable_all().build()?;
            ready.send(())?;
            rt.block_on(async move {
                start.wait_for(|go| *go).await?;
                let (mut count, mut checksum) = (0, 0);
                loop {
                    // Reserve an ordered context before dequeue, like hardware.
                    let permit = slots.acquire().await?;
                    // Only dequeue is serialized. The lock is dropped BEFORE
                    // running the CPU workload, allowing w parallel workers.
                    let event = { rx.lock().await.recv().await };
                    let Some(event) = event else { break };
                    permit.forget();
                    if event.sequence >= c.events as u64
                        || event.workload != workload(event.sequence)
                    {
                        return Err("Invalid worker payload".into());
                    }
                    checksum ^= hash(event);
                    completed[event.sequence as usize].store(now_ns(), Ordering::Relaxed);
                    tx.send(event).await?;
                    count += 1;
                }
                Ok((count, checksum))
            })
        }));
    }
    drop(completion_tx);
    drop(input_rx);
    let consumer = {
        let (admission, sent, mut start, ready) =
            (admission.clone(), sent.clone(), start_rx, ready_tx.clone());
        let cpu = cpus[c.workers + 1];
        thread::spawn(move || -> Result<()> {
            pin(cpu)?;
            let rt = Builder::new_current_thread().enable_all().build()?;
            ready.send(())?;
            let result = rt.block_on(async move {
                start.wait_for(|go| *go).await?;
                // Two async tasks on ONE consumer OS thread: no hidden extra
                // reorder core. Tokio channels may cross runtime boundaries.
                let (ordered, result) = tokio::try_join!(
                    reorder(completion_rx, directed_tx, slots, c),
                    consume(directed_rx, admission, sent, c)
                )?;
                let () = ordered;
                Ok(result)
            });
            result_tx
                .send(result)
                .map_err(|_| "Producer stopped before results".into())
        })
    };
    drop(ready_tx);
    let rt = Builder::new_current_thread().enable_all().build()?;
    pin(cpus[0])?;
    for _ in 0..=c.workers {
        ready_rx.recv_timeout(Duration::from_secs(10))?;
    }
    println!(
        "Tokio: N={}, QE={} bytes, workers={}, sequence numbers={}",
        c.events,
        size_of::<Event>(),
        c.workers,
        c.sequence_numbers
    );
    println!(
        "CPU affinity: producer={} consumer={} workers={}",
        cpus[0],
        cpus[c.workers + 1],
        cpus[1..=c.workers]
            .iter()
            .map(usize::to_string)
            .collect::<Vec<_>>()
            .join(",")
    );
    println!(
        "Ordering: software ordered; admission window={}; directed queue depth={}",
        c.window, c.queue_depth
    );
    let begin = now_ns();
    start_tx.send(true)?;
    let mut result = rt.block_on(async {
        tokio::time::timeout(Duration::from_secs(60), async {
            for sequence in 0..c.events {
                admission.acquire().await?.forget();
                let event = Event {
                    sequence: sequence as u64,
                    workload: workload(sequence as u64),
                    reserved: [0; 6],
                };
                sent[sequence].store(now_ns(), Ordering::Release);
                input_tx.send(event).await?;
            }
            drop(input_tx);
            result_rx.await?
        })
        .await
        .map_err(|_| "Timed out after 60 seconds")?
    })?;
    let (mut processed, mut checksum) = (0, 0);
    for worker in workers {
        let (count, sum) = worker.join().map_err(|_| "Worker panicked")??;
        processed += count;
        checksum ^= sum;
    }
    consumer.join().map_err(|_| "Consumer panicked")??;
    if processed != c.events {
        return Err("Worker count mismatch".into());
    }
    let (mut inversions, mut latest) = (0, 0);
    for time in completed.iter() {
        let time = time.load(Ordering::Relaxed);
        if time < latest {
            inversions += 1;
        }
        latest = latest.max(time);
    }
    let sum: u128 = result.latency.iter().map(|&x| x as u128).sum();
    result.latency.sort_unstable();
    let percentile =
        |p: usize| result.latency[((p as u128 * c.events as u128).div_ceil(100) - 1) as usize];
    let elapsed = result.end - begin;
    println!(
        "Ordering PASS: all {} events received in strict 0..{} order",
        c.events,
        c.events - 1
    );
    println!("Out-of-order worker completions: {inversions} (checksum={checksum:x})");
    if c.workers > 1 && inversions == 0 {
        println!("NOTE: this run did not exercise out-of-order completion");
    }
    println!("Total runtime: {elapsed} ns");
    println!(
        "Total throughput: {:.2} events/sec",
        c.events as f64 * 1e9 / elapsed as f64
    );
    println!("Average latency: {:.2} ns", sum as f64 / c.events as f64);
    println!(
        "p95 latency: {} ns\np99 latency: {} ns",
        percentile(95),
        percentile(99)
    );
    println!(
        "Latency: first send attempt to consumer receive; admission window={}; nearest-rank percentiles.",
        c.window
    );
    Ok(())
}
fn main() {
    let result = Config::parse().and_then(|config| match config {
        Some(c) => run(c),
        None => Ok(()),
    });
    if let Err(error) = result {
        eprintln!("Error: {error}");
        // Exit also terminates other runtime threads after a failure/timeout.
        std::process::exit(1);
    }
}
