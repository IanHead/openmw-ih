//! clone <directory> <model.safetensors of kyutai/pocket-tts> <recording.f32> <rate> <out.voice>: makes a voice.
//! The recording is raw mono: ffmpeg -i recording -ac 1 -f f32le recording.f32
fn main() -> anyhow::Result<()> {
    let args: Vec<String> = std::env::args().collect();
    let samples: Vec<f32> =
        std::fs::read(&args[3])?.chunks_exact(4).map(|b| f32::from_le_bytes([b[0], b[1], b[2], b[3]])).collect();
    let start = std::time::Instant::now();
    let (voice, loudness) = openmw_speech::make_voice(args[1].as_ref(), args[2].as_ref(), &samples, args[4].parse()?)?;
    println!("{loudness:.0} in {:.1} s", start.elapsed().as_secs_f64());
    Ok(std::fs::write(&args[5], voice)?)
}
