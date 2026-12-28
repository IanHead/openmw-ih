//! Makes a voice from a recording. The part of the model that listens does not come with the game: it is in the file
//! that Kyutai hands out to those who accept its terms. The steps are those of Pocket TTS's Python program.

use crate::model::{Cpu, Speaker, Tensor};
use anyhow::{Context, Result, bail};
use ptts::mimi::MimiConfig;
use ptts::transformer::LayerAttentionState;
use ptts::tts_model::{MimiEnc, SpeakerMimiConfig, TTSConfig};
use std::path::Path;

const RATE: usize = 24000;
const MOST_SECONDS: usize = 30;
const LEAST_SECONDS: usize = 2;
/// Spoken to find out how loud the voice is.
const LINES: [&str; 2] = [
    "Welcome, outlander. Speak quickly, or leave me to my work.",
    "Have you seen a ring? It was my family's. I'm sure one of the guards took it.",
];

/// Pocket TTS's `mimi` section for the encoder, which is larger than the decoder.
fn encoder_config(decoder: &MimiConfig) -> MimiConfig {
    MimiConfig {
        dimension: 512,
        n_filters: 64,
        kernel_size: 7,
        transformer_d_model: 512,
        transformer_num_heads: 8,
        transformer_num_layers: 2,
        transformer_context: 249,
        transformer_dim_feedforward: 2048,
        ..decoder.clone()
    }
}

/// The voice file, and how loud it speaks on the scale of `loudness.txt`.
pub fn make_voice(dir: &Path, weights: &Path, samples: &[f32], rate: usize) -> Result<(Vec<u8>, f32)> {
    if rate == 0 || samples.iter().any(|v| !v.is_finite()) {
        bail!("the recording cannot be read")
    }
    let sound = prepare(resample(samples, rate, RATE))?;
    let (speaker, vb, mut config) = Speaker::load(dir, weights)
        .context("Kyutai's file is damaged, or it is another one than languages/english_18m_refl_2026-10/model.safetensors")?;
    config.speaker_mimi = Some(SpeakerMimiConfig { prefix: "mimi".into(), mimi: encoder_config(&config.mimi) });
    let voice = listen(&speaker, &vb, &config, sound)?;

    speaker.add_voice("new", &voice)?;
    let (mut total, mut count) = (0.0, 0);
    for line in LINES {
        speaker.say("new", line, 1, &mut |part: &[f32]| {
            total += part.iter().map(|v| (*v as f64).powi(2)).sum::<f64>();
            count += part.len();
            true
        })?;
    }
    let loudness = (total / count.max(1) as f64).sqrt() * 32768.0;
    if loudness < 10.0 {
        bail!("the new voice stays silent, try another recording")
    }
    Ok((voice, loudness as f32))
}

fn listen(speaker: &Speaker, vb: &xn::nn::Path<xn::CpuDevice>, config: &TTSConfig, sound: Vec<f32>) -> Result<Vec<u8>> {
    // The file that everybody can download has nothing but zeros there.
    let first = vb.tensor("mimi.encoder.model.0.conv.weight", (64, 1, 7));
    let heard: Tensor = match first {
        Ok(first) if first.to_vec()?.iter().any(|v: &f32| *v != 0.0) => {
            let encoder = MimiEnc::<Cpu>::load(vb, config)?;
            encoder.encode_audio(&Tensor::from_vec(sound, (1, 1, ()), &xn::CPU)?)?
        }
        _ => bail!("this is the file without voice copying, it has to be the one from huggingface.co/kyutai/pocket-tts"),
    };
    let model = &speaker.model;
    let mut state = model.init_flow_lm_state(1, model.voice_prompt_len(heard.dims3()?.1))?;
    model.prompt_audio(&mut state, &heard)?;

    let layers = &state.flow_lm_state.transformer_state.layer_states;
    let mut bytes = Vec::new();
    for layer in layers {
        let LayerAttentionState::FlowLm(layer) = layer else { bail!("not a voice model") };
        let (_, _, heads, width) = layer.k_cache.dims4()?;
        if bytes.is_empty() {
            for size in [layers.len(), layer.current_end, heads, width] {
                bytes.extend((size as u32).to_le_bytes());
            }
        }
        for cache in [&layer.k_cache, &layer.v_cache] {
            let values = cache.narrow(1, 0..layer.current_end)?.contiguous()?.to_vec()?;
            bytes.extend(values.iter().flat_map(|v| half::f16::from_f32(*v).to_le_bytes()));
        }
    }
    Ok(bytes)
}

fn loudness(part: &[f32]) -> f32 {
    (part.iter().map(|v| v * v).sum::<f32>() / part.len() as f32).sqrt()
}

/// Without silence around it, at a set loudness, no longer than the model takes, and ending in a pause.
fn prepare(mut sound: Vec<f32>) -> Result<Vec<f32>> {
    const FRAME: usize = RATE / 50;
    ptts::utils::normalize_loudness(&mut sound, RATE as u32)?;
    let peak = sound.iter().fold(0f32, |peak, v| peak.max(v.abs()));
    // The library aims at -18 LUFS, Pocket TTS's own voices are nearer to -20. No peaks above -2 dB.
    let gain = 0.794f32.min(0.794 / peak.max(1e-6));
    sound.iter_mut().for_each(|v| *v *= gain);

    let loud = |part: &[f32]| loudness(part) > 0.0056; // -45 dB
    let first = sound.chunks(FRAME).position(loud);
    let last = sound.chunks(FRAME).rposition(loud);
    let (Some(first), Some(last)) = (first, last) else { bail!("the recording is silent") };
    let begin = (first * FRAME).saturating_sub(RATE / 10);
    let end = ((last + 1) * FRAME + RATE / 10).min(sound.len()).min(begin + MOST_SECONDS * RATE);
    let mut sound = sound[begin..end].to_vec();

    // A voice that stops in the middle of a word goes on with it whenever it speaks.
    let frames: Vec<f32> = sound.chunks_exact(FRAME).map(loudness).collect();
    let most = frames.iter().copied().fold(0f32, f32::max);
    let last = frames.iter().rposition(|v| *v > most * 0.017783); // 35 dB below
    sound.truncate(last.map_or(0, |last| (last + 1) * FRAME));
    if sound.len() < LEAST_SECONDS * RATE {
        bail!("the recording is too short, it takes 10 to 30 seconds of speech")
    }
    let length = sound.len();
    for (i, v) in sound[length - FRAME..].iter_mut().enumerate() {
        *v *= 1.0 - i as f32 / (FRAME - 1) as f32;
    }
    sound.resize(length + RATE * 8 / 100, 0.0);
    Ok(sound)
}

/// By a windowed sinc, which leaves out what the new rate cannot hold.
fn resample(from: &[f32], rate_from: usize, rate_to: usize) -> Vec<f32> {
    if rate_from == rate_to {
        return from.to_vec();
    }
    const LOBES: f64 = 24.0;
    let step = rate_from as f64 / rate_to as f64;
    let cut = (1.0 / step).min(1.0) * 0.97;
    let reach = LOBES / cut;
    (0..(from.len() as f64 / step) as usize)
        .map(|i| {
            let at = i as f64 * step;
            let begin = (at - reach).ceil().max(0.0) as usize;
            let end = ((at + reach).floor() as usize + 1).min(from.len());
            let mut sum = 0.0;
            for (k, v) in from[begin..end].iter().enumerate() {
                let x = (begin + k) as f64 - at;
                let turn = std::f64::consts::PI * x * cut;
                let sinc = if turn.abs() < 1e-9 { 1.0 } else { turn.sin() / turn };
                let window = (std::f64::consts::FRAC_PI_2 * x / reach).cos().powi(2);
                sum += *v as f64 * sinc * window;
            }
            (sum * cut) as f32
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tone(hertz: f64, rate: usize, seconds: usize) -> Vec<f32> {
        let turn = std::f64::consts::TAU * hertz / rate as f64;
        (0..rate * seconds).map(|i| (0.3 * (i as f64 * turn).sin()) as f32).collect()
    }

    #[test]
    fn resampling_keeps_what_fits() {
        for rate in [8000, 22050, 44100, 48000] {
            let made = resample(&tone(1000.0, rate, 1), rate, RATE);
            let wanted = tone(1000.0, RATE, 1);
            assert!((made.len() as i64 - RATE as i64).abs() <= 1);
            for i in 500..made.len() - 500 {
                assert!((made[i] - wanted[i]).abs() < 0.002, "{rate} {i} {} {}", made[i], wanted[i]);
            }
        }
        let gone = resample(&tone(15000.0, 48000, 1), 48000, RATE);
        assert!(loudness(&gone[500..gone.len() - 500]) < 0.002);
    }

    #[test]
    fn silence_is_cut() {
        let mut sound = vec![0.0; RATE * 2];
        sound.extend(tone(300.0, RATE, 5));
        sound.extend(vec![0.0; RATE * 3]);
        let made = prepare(sound).unwrap();
        let seconds = made.len() as f64 / RATE as f64;
        assert!((seconds - 5.18).abs() < 0.05, "{seconds}");
        assert!(prepare(vec![0.0; RATE * 5]).is_err());
        assert!(prepare(tone(300.0, RATE, 1)).is_err());
        assert!(prepare(tone(300.0, RATE, 60)).unwrap().len() <= RATE * 31);
        assert!(prepare(Vec::new()).is_err());
    }
}
