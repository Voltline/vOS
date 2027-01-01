// Built on vOS by its own cargo and rustc (the rustc smoke group).
use std::sync::mpsc;
use std::thread;

greet_macro::make_greeting!(rust_demo);

fn sum_in_threads(n: u64) -> u64 {
    let (tx, rx) = mpsc::channel();
    for part in 0..4 {
        let tx = tx.clone();
        thread::spawn(move || {
            let sum: u64 = (part * n / 4 + 1..=(part + 1) * n / 4).sum();
            tx.send(sum).unwrap();
        });
    }
    drop(tx);
    rx.iter().sum()
}

fn main() {
    println!("{}", greeting());
    println!("target {} vendor {}", env!("DEMO_TARGET"), if cfg!(target_vendor = "vos") { "vos" } else { "other" });
    println!("sum {}", sum_in_threads(1000));
    println!("rust_demo: OK");
}

#[cfg(test)]
mod tests {
    #[test]
    fn sums() {
        assert_eq!(super::sum_in_threads(100), 5050);
    }
}
