//! say <directory> <voice> <out.wav> <text> [seed]: speaks to a file and tells how long it took.
use std::time::Instant;

fn main() -> anyhow::Result<()> {
    let args: Vec<String> = std::env::args().collect();
    let seed = args.get(5).map_or(Ok(1), |v| v.parse())?;
    let start = Instant::now();
    let speaker = openmw_speech::Speaker::open(args[1].as_ref())?;
    println!("loaded in {:.0} ms", start.elapsed().as_secs_f64() * 1e3);
    for _ in 0..2 {
        let start = Instant::now();
        let (mut sound, mut first) = (Vec::new(), 0.0);
        speaker.say(&args[2], &args[4], seed, &mut |part: &[f32]| {
            if sound.is_empty() {
                first = start.elapsed().as_secs_f64();
            }
            sound.extend_from_slice(part);
            true
        })?;
        let (took, rate) = (start.elapsed().as_secs_f64(), speaker.sample_rate());
        let length = sound.len() as f64 / rate as f64;
        println!("first {:.0} ms, {length:.1} s in {took:.2} = {:.1}x", first * 1e3, length / took);
        let size = sound.len() as u32 * 2;
        let mut wav = b"RIFF".to_vec();
        wav.extend((size + 36).to_le_bytes());
        wav.extend(b"WAVEfmt \x10\0\0\0\x01\0\x01\0");
        wav.extend((rate as u32).to_le_bytes());
        wav.extend((rate as u32 * 2).to_le_bytes());
        wav.extend(b"\x02\0\x10\0data");
        wav.extend(size.to_le_bytes());
        wav.extend(sound.iter().flat_map(|v| ((v.clamp(-1.0, 1.0) * 32767.0) as i16).to_le_bytes()));
        std::fs::write(&args[3], wav)?;
    }
    Ok(())
}
