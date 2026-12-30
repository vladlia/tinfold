use std::collections::HashMap;

// Preorder puts the left child at i + 1. A zero right index marks a leaf.
// Even the stretch tree has fewer than 2^20 nodes.
#[derive(Clone, Copy, Default)]
struct Node {
    right: u32,
}

fn build(nodes: &mut [Node], i: usize, depth: usize) {
    let right = i + (1 << depth);
    nodes[i].right = right as u32;
    if depth > 1 {
        build(nodes, i + 1, depth - 1);
        build(nodes, right, depth - 1);
    }
}

fn count(nodes: &[Node], mut i: usize) -> usize {
    let mut total = 1;
    while nodes[i].right != 0 {
        total += 1 + count(nodes, nodes[i].right as usize);
        i += 1;
    }
    total
}

// Reverse preorder computes both child hashes before the parent.
fn hash_tree(nodes: &[Node], hashes: &mut [u32]) -> usize {
    for i in (0..nodes.len()).rev() {
        let right = nodes[i].right as usize;
        hashes[i] = if right == 0 {
            1
        } else {
            hashes[i + 1] + hashes[right]
        };
    }
    hashes[0] as usize
}

fn valid(nodes: &[Node], hashes: &[u32], i: usize) -> bool {
    let right = nodes[i].right as usize;
    hashes[i] != 0 && (right == 0 || (valid(nodes, hashes, i + 1) && valid(nodes, hashes, right)))
}

fn measure(nodes: &[Node], merkle: bool, verify: bool) -> usize {
    if !merkle {
        return count(nodes, 0);
    }
    let mut hashes = vec![0; nodes.len()];
    let root = hash_tree(nodes, &mut hashes);
    if verify {
        assert!(valid(nodes, &hashes, 0));
    }
    root
}

fn tree(depth: usize) -> Vec<Node> {
    let mut nodes = vec![Node::default(); (2 << depth) - 1];
    build(&mut nodes, 0, depth);
    nodes
}

fn trees(depth: usize, merkle: bool) {
    println!("{}", measure(&tree(depth + 1), merkle, true));
    let kept = tree(depth);
    for d in (4..=depth).step_by(2) {
        let mut sum = 0;
        for _ in 0..(1 << (depth - d + 4)) {
            sum += measure(&tree(d), merkle, false);
        }
        println!("{sum}");
    }
    println!("{}", measure(&kept, merkle, true));
}

#[derive(Clone, Copy, Default)]
struct Link {
    key: usize,
    prev: usize,
    next: usize,
}

// Slot zero anchors a circular list. Its successor is the next victim.
fn touch(links: &mut [Link], i: usize) {
    let Link { prev, next, .. } = links[i];
    links[prev].next = next;
    links[next].prev = prev;
    let tail = links[0].prev;
    links[tail].next = i;
    links[i].prev = tail;
    links[i].next = 0;
    links[0].prev = i;
}

fn advance(seed: usize) -> usize {
    (seed * 1103515245 + 12345) & 0x7fffffff
}

fn lru(cap: usize, rounds: usize) {
    let mut index = HashMap::with_capacity(cap);
    let mut links = vec![Link::default(); cap + 1];
    for i in 0..cap {
        links[i].next = i + 1;
        links[i + 1].prev = i;
    }
    links[0].prev = cap;
    let (mut writes, mut reads, mut hits) = (0, 1, 0);
    for _ in 0..rounds {
        writes = advance(writes);
        let key = writes % (10 * cap);
        if let Some(&i) = index.get(&key) {
            touch(&mut links, i);
        } else {
            let first = links[0].next;
            if index.len() == cap {
                index.remove(&links[first].key);
            }
            links[first].key = key;
            index.insert(key, first);
            touch(&mut links, first);
        }
        reads = advance(reads);
        if let Some(&i) = index.get(&(reads % (10 * cap))) {
            touch(&mut links, i);
            hits += 1;
        }
    }
    println!("{hits}\n{}", rounds - hits);
}

fn main() {
    let mut args = std::env::args().skip(1);
    let name = args.next().unwrap();
    let n: usize = args.next().unwrap().parse().unwrap();
    match name.as_str() {
        "lru" if (1..=1000).contains(&n) => lru(n, args.next().unwrap().parse().unwrap()),
        "binarytrees" if (6..=18).contains(&n) => trees(n, false),
        "merkletrees" if (6..=17).contains(&n) => trees(n, true),
        _ => panic!("invalid benchmark or input"),
    }
}
