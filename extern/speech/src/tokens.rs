//! The model's vocabulary, a SentencePiece unigram model written out as `score<TAB>piece` lines: the best split of a
//! text is the one with the highest sum of scores.

use anyhow::{Context, Result};
use std::collections::HashMap;

const SPACE: char = '\u{2581}';
const UNKNOWN_PENALTY: f32 = 10.0;

pub struct Tokens {
    pieces: Vec<String>,
    scores: Vec<f32>,
    ids: HashMap<String, u32>,
    bytes: [Option<u32>; 256],
    longest: usize,
    unknown: f32,
}

impl Tokens {
    pub fn parse(text: &str) -> Result<Self> {
        let mut tokens = Self {
            pieces: Vec::new(),
            scores: Vec::new(),
            ids: HashMap::new(),
            bytes: [None; 256],
            longest: 0,
            unknown: 0.0,
        };
        for line in text.lines() {
            let (score, piece) = line.split_once('\t').context("bad line in the token list")?;
            let id = tokens.pieces.len() as u32;
            // Control pieces have no score and are never made from text.
            if let Ok(score) = score.parse::<f32>() {
                tokens.ids.insert(piece.to_string(), id);
                tokens.longest = tokens.longest.max(piece.chars().count());
                tokens.unknown = tokens.unknown.min(score);
                tokens.scores.push(score);
            } else {
                if let Some(byte) = piece
                    .strip_prefix("<0x")
                    .and_then(|v| v.strip_suffix('>'))
                    .and_then(|v| u8::from_str_radix(v, 16).ok())
                {
                    tokens.bytes[byte as usize] = Some(id);
                }
                tokens.scores.push(0.0);
            }
            tokens.pieces.push(piece.to_string());
        }
        tokens.unknown -= UNKNOWN_PENALTY;
        Ok(tokens)
    }

    pub fn len(&self) -> usize {
        self.pieces.len()
    }
}

impl ptts::Tokenizer for Tokens {
    fn encode(&self, text: &str) -> xn::Result<Vec<u32>> {
        if text.is_empty() {
            return Ok(Vec::new());
        }
        let text: String = std::iter::once(SPACE)
            .chain(text.chars().map(|c| if c == ' ' { SPACE } else { c }))
            .collect();
        let starts: Vec<usize> = text.char_indices().map(|(i, _)| i).chain([text.len()]).collect();
        let n = starts.len() - 1;
        // Per position: the best score up to it, where its last piece starts and which one it is.
        let mut best: Vec<(f32, usize, Option<u32>)> = vec![(f32::NEG_INFINITY, 0, None); n + 1];
        best[0].0 = 0.0;
        for from in 0..n {
            let score = best[from].0;
            for to in from + 1..=(from + self.longest).min(n) {
                let id = self.ids.get(&text[starts[from]..starts[to]]).copied();
                let own = match id {
                    Some(id) => self.scores[id as usize],
                    None if to == from + 1 => self.unknown,
                    None => continue,
                };
                if score + own > best[to].0 {
                    best[to] = (score + own, from, id);
                }
            }
        }
        let mut path = Vec::new();
        let mut at = n;
        while at > 0 {
            let (_, from, id) = best[at];
            path.push((from, at, id));
            at = from;
        }
        let mut out = Vec::with_capacity(path.len());
        for (from, to, id) in path.into_iter().rev() {
            match id {
                Some(id) => out.push(id),
                None => out.extend(
                    text[starts[from]..starts[to]]
                        .bytes()
                        .map(|b| self.bytes[b as usize].unwrap_or(0)),
                ),
            }
        }
        Ok(out)
    }

    fn decode(&self, tokens: &[u32]) -> xn::Result<String> {
        Ok(tokens
            .iter()
            .filter_map(|&t| self.pieces.get(t as usize))
            .map(|p| p.replace(SPACE, " "))
            .collect())
    }
}
