# Spoken dialogue

- Speech model: [Pocket TTS](https://github.com/kyutai-labs/pocket-tts) `english_18m_refl_2026-10` by Kyutai,
  CC BY 4.0. Changed: the voice copying part is left out and the tables are stored as half floats.
- `src/text.rs` and `src/model.rs` follow Pocket TTS's Rust port, MIT, Kyutai (see `LICENSE`).
- The model runs on [xn-ptts](https://github.com/gradium-ai/xn-ptts) and [xn](https://github.com/LaurentMazare/xn),
  MIT or Apache-2.0. `LICENSES.txt` has the notices of all packages the library is built with.
- `openmw-ih-dunmer`, the voice of Dark Elf men: given to this project by [IanHead](https://github.com/IanHead),
  CC0. Used as it is, without effects.
- The other voices, from [Kyutai's collection](https://huggingface.co/kyutai/tts-voices):
  - charles, eve, george, jane, mary and all that begin with `v_`: speakers of the
    [VCTK corpus](https://datashare.ed.ac.uk/handle/10283/3443), University of Edinburgh, CC BY 4.0. Changed: see below.
  - all that begin with `d_`: given to the Unmute Voice Donation Project, CC0.
  - bill_boerst, caro_davy, peter_yearsley: LibriVox readers, from
    [Voice-Zero](https://github.com/OwenTyme/voice-zero), CC0.

  Changed: made clearer, those that end in `_low` or `_high` lowered or raised in pitch, and made into voice files for
  the speech model.
- Part of the pronunciation list and the settings of most voice effects come from
  [LORKHAN](https://github.com/Dwemer-Dynamics/LORKHAN) by Dwemer Dynamics, GPL-3.0.

All speech made with this is machine made. None of the voices belongs to an actor of the game.
