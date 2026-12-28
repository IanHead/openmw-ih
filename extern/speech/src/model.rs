//! Loading the model and speaking with it. After `model.rs` of Pocket TTS's Rust port (MIT, Kyutai), which runs on
//! the same primitives: one thread makes the speech frame by frame, a second one turns the frames into sound.

use crate::text::{prepare_text_prompt, split_into_best_sentences};
use crate::tokens::Tokens;
use anyhow::{Context, Result, bail};
use ptts::flow_lm::{FlowLMState, StepInput};
use ptts::transformer::{LayerAttentionState, StreamingMHAState, StreamingTransformerState};
use ptts::tts_model::{TTSConfig, TTSModel, TTSState};
use rand::SeedableRng;
use rand_distr::{Distribution, Normal};
use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{Receiver, Sender, TryRecvError};
use std::sync::{Arc, Mutex};

pub type Cpu = xn::Unquantized<f32, xn::CpuDevice>;
pub type Tensor = xn::Tensor<f32, xn::CpuDevice>;
type Voice = StreamingTransformerState<f32, xn::CpuDevice>;

/// Where the audio goes. False stops the speech.
pub type Sink<'a> = &'a mut (dyn FnMut(&[f32]) -> bool + Send);

/// How many tokens are spoken in one go: the model was trained on single sentences.
const MAX_TOKENS: usize = 50;
const TOKENS_PER_SECOND: f64 = 3.0;
const EXTRA_SECONDS: f64 = 2.0;
const TEMPERATURE: f32 = 0.3;
/// Before speech starts, some voices look finished: a short text would end before its word.
const MIN_FRAMES: usize = 6;
const SPEAKER_SINK: &str = "flow_lm.condition_provider.conditioners.speaker_wavs.sink";

struct Noise {
    rng: rand::rngs::StdRng,
    normal: Normal<f32>,
}

impl ptts::flow_lm::Rng for Noise {
    fn sample(&mut self) -> f32 {
        self.normal.sample(&mut self.rng)
    }
}

/// The tokenizer as the model holds it, shared with the splitting into sentences.
struct SharedTokens(Arc<Tokens>);

impl ptts::Tokenizer for SharedTokens {
    fn encode(&self, text: &str) -> xn::Result<Vec<u32>> {
        self.0.encode(text)
    }
    fn decode(&self, tokens: &[u32]) -> xn::Result<String> {
        self.0.decode(tokens)
    }
}

pub struct Speaker {
    dir: PathBuf,
    pub(crate) model: TTSModel<Cpu>,
    tokens: Arc<Tokens>,
    sample_rate: usize,
    frame_rate: f64,
    voices: Mutex<HashMap<String, Arc<Voice>>>,
}

impl Speaker {
    pub fn open(dir: &Path) -> Result<Self> {
        Ok(Self::load(dir, &dir.join("model.safetensors"))?.0)
    }

    /// With the weights of another file, which come back for what the speaker does not need.
    pub(crate) fn load(dir: &Path, path: &Path) -> Result<(Self, xn::nn::Path<xn::CpuDevice>, TTSConfig)> {
        let read = |name: &str| {
            let path = dir.join(name);
            std::fs::read_to_string(&path).with_context(|| format!("cannot read {}", path.display()))
        };
        // Two threads beside the one that calls: more gain little and take cores from the game.
        xn::threadpool::start_pool_with(
            xn::threadpool::PoolConfig { workers: 1, spin_budget: None },
            |job| {
                let _ = std::thread::Builder::new().name("speech".into()).spawn(job);
            },
        );
        let config: TTSConfig = serde_json::from_str(&read("config.json")?)?;
        let tokens = Arc::new(Tokens::parse(&read("tokens.txt")?)?);
        if tokens.len() != config.flow_lm.n_bins {
            bail!("the token list has {} entries instead of {}", tokens.len(), config.flow_lm.n_bins)
        }
        let weights = xn::nn::VB::load_with_key_map(&[path], xn::CPU, |name: &str| {
            let name = ptts::loader::remap_key(name)?;
            Some(if name == "flow_lm.bos_before_voice" { SPEAKER_SINK.to_string() } else { name })
        })
        .with_context(|| format!("cannot load {}", path.display()))?;
        let weights = weights.root();
        let model = TTSModel::<Cpu>::load(
            &weights,
            Box::new(SharedTokens(tokens.clone())),
            &config,
            &HashMap::new(),
        )?;
        let speaker = Self {
            dir: dir.to_path_buf(),
            model,
            tokens,
            sample_rate: config.mimi.sample_rate,
            frame_rate: config.mimi.frame_rate,
            voices: Mutex::default(),
        };
        Ok((speaker, weights, config))
    }

    pub fn sample_rate(&self) -> usize {
        self.sample_rate
    }

    fn voice(&self, name: &str) -> Result<Arc<Voice>> {
        let mut voices = self.voices.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(voice) = voices.get(name) {
            return Ok(voice.clone());
        }
        let path = self.dir.join("voices").join(format!("{name}.voice"));
        let voice = std::fs::read(&path)
            .map_err(Into::into)
            .and_then(|bytes| read_voice(&bytes, self.model.device()))
            .with_context(|| format!("cannot load the voice {}", path.display()))?;
        Ok(voices.entry(name.to_string()).or_insert(Arc::new(voice)).clone())
    }

    /// Adds a voice that is not in the directory, or takes the place of one that is.
    pub fn add_voice(&self, name: &str, bytes: &[u8]) -> Result<()> {
        let voice = read_voice(bytes, self.model.device()).with_context(|| format!("cannot load the voice {name}"))?;
        self.voices.lock().unwrap_or_else(|e| e.into_inner()).insert(name.to_string(), Arc::new(voice));
        Ok(())
    }

    /// Speaks `text`, handing out the audio as it is made. The same seed gives the same speech.
    pub fn say(&self, voice: &str, text: &str, seed: u64, sink: Sink) -> Result<()> {
        let voice = self.voice(voice)?;
        let mut noise = Noise {
            rng: rand::rngs::StdRng::seed_from_u64(seed),
            normal: Normal::new(0.0, TEMPERATURE.sqrt())?,
        };
        let stop = AtomicBool::new(false);
        // Numbers and abbreviations as words.
        let text = ptts::preprocess::Normalize::for_lang(ptts::preprocess::Lang::En).apply(text);
        for part in split_into_best_sentences(self.tokens.as_ref(), &text, MAX_TOKENS)? {
            if stop.load(Ordering::Relaxed) {
                break;
            }
            self.say_part(&voice, &part, &mut noise, &stop, sink)?;
        }
        Ok(())
    }

    fn say_part(
        &self,
        voice: &Voice,
        text: &str,
        noise: &mut Noise,
        stop: &AtomicBool,
        sink: Sink,
    ) -> Result<()> {
        use ptts::Tokenizer;
        let (text, tail) = prepare_text_prompt(text)?;
        let tokens = self.tokens.encode(&text)?;
        let seconds = tokens.len() as f64 / TOKENS_PER_SECOND + EXTRA_SECONDS;
        let max_frames = (seconds * self.frame_rate).ceil() as usize;
        let used = match voice.layer_states.first() {
            Some(LayerAttentionState::FlowLm(state)) => state.current_end,
            _ => 0,
        };
        let mut state = TTSState {
            flow_lm_state: FlowLMState {
                transformer_state: voice.with_seq_budget(used + tokens.len() + max_frames)?,
                conditions: None,
            },
        };
        self.model.prompt_text(&mut state, &tokens)?;

        let (frames, queue) = std::sync::mpsc::channel();
        std::thread::scope(|scope| {
            let decoder = scope.spawn(move || self.decode(queue, stop, sink));
            let made = self.make_frames(&mut state, max_frames, tail + 2, noise, stop, &frames);
            // Ends the decoder, also after an error.
            drop(frames);
            let decoded = decoder.join().unwrap_or_else(|_| bail!("the decoder panicked"));
            made.and(decoded)
        })
    }

    fn make_frames(
        &self,
        state: &mut TTSState<Cpu>,
        max_frames: usize,
        tail: usize,
        noise: &mut Noise,
        stop: &AtomicBool,
        out: &Sender<Tensor>,
    ) -> Result<()> {
        let mut previous: Option<Tensor> = None;
        let mut end = None;
        for frame in 0..max_frames {
            let input = match &previous {
                None => StepInput::Bos { batch: 1 },
                Some(latent) => StepInput::Latent(latent),
            };
            let (latent, finished) = self.model.generate_step(state, input, noise)?;
            if finished && end.is_none() && frame >= MIN_FRAMES {
                end = Some(frame);
            }
            if end.is_some_and(|end| frame >= end + tail)
                || stop.load(Ordering::Relaxed)
                || out.send(latent.clone()).is_err()
            {
                break;
            }
            previous = Some(latent);
        }
        Ok(())
    }

    /// Turns the frames into sound, as many as are waiting at once.
    fn decode(&self, queue: Receiver<Tensor>, stop: &AtomicBool, sink: Sink) -> Result<()> {
        let mut state = self.model.init_mimi_state(1)?;
        // A fresh decoder begins with a small step, heard as a click.
        let fade = self.sample_rate / 200;
        let mut first = true;
        while let Ok(latent) = queue.recv() {
            let mut latents = vec![latent];
            let mut finished = false;
            loop {
                match queue.try_recv() {
                    Ok(latent) => latents.push(latent),
                    Err(TryRecvError::Empty) => break,
                    Err(TryRecvError::Disconnected) => {
                        finished = true;
                        break;
                    }
                }
            }
            let latents: Vec<&Tensor> = latents.iter().collect();
            let mut sound = self.model.decode_latent(&Tensor::cat(&latents, 1)?, &mut state)?.to_vec()?;
            if std::mem::take(&mut first) {
                for (i, sample) in sound.iter_mut().take(fade).enumerate() {
                    *sample *= i as f32 / fade as f32;
                }
            }
            if !sink(&sound) {
                stop.store(true, Ordering::Relaxed);
                break;
            }
            if finished {
                break;
            }
        }
        Ok(())
    }
}

/// A voice is the model's state after hearing a few seconds of it: four u32 (layers, positions, heads, width), then
/// per layer the keys and the values as half floats. Written by `getmodel.py` and `clone.rs`.
fn read_voice(bytes: &[u8], device: &xn::CpuDevice) -> Result<Voice> {
    let (head, data) = bytes.split_at_checked(16).context("too short")?;
    let size = |i: usize| u32::from_le_bytes(head[i * 4..i * 4 + 4].try_into().unwrap()) as usize;
    let (layers, positions, heads, width) = (size(0), size(1), size(2), size(3));
    let plane = positions * heads * width * 2;
    if plane == 0 || data.len() != layers * plane * 2 {
        bail!("wrong size")
    }
    let mut planes = data.chunks_exact(plane).map(|plane| {
        let values = plane.chunks_exact(2).map(|b| half::f16::from_le_bytes([b[0], b[1]]).to_f32());
        Tensor::from_vec(values.collect(), (1, positions, heads, width), device)
    });
    let mut layer_states = Vec::with_capacity(layers);
    for _ in 0..layers {
        layer_states.push(LayerAttentionState::FlowLm(StreamingMHAState {
            k_cache: planes.next().context("too short")??,
            v_cache: planes.next().context("too short")??,
            current_end: positions,
        }));
    }
    Ok(StreamingTransformerState { layer_states })
}
