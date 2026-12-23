// The page's half of MatchLedgerSoundMixer.cpp, on its main thread: keeps each sound file as the game-file reader made
// it (Ogg Vorbis or WAV), outside the viewer's memory, and decodes one when the mixer asks, at the sound's own sample
// rate, into the viewer's memory. A sound of more than two channels is mixed down as WebAudio mixes for two speakers.

addToLibrary({
  $MLSounds: {
    files: new Map(),
    wanted: new Set(),
    decoders: new Map(),

    // The sample rate the file states, so the browser decodes it without resampling; 0 when it can't be read.
    rateOf(bytes) {
      const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
      const text = (at, length) => String.fromCharCode(...bytes.subarray(at, at + length));
      if (bytes.length > 64 && text(0, 4) === 'OggS') {
        const packet = 27 + bytes[26];
        if (text(packet + 1, 6) === 'vorbis') return view.getUint32(packet + 12, true);
      }
      if (bytes.length > 28 && text(0, 4) === 'RIFF' && text(8, 4) === 'WAVE') {
        for (let at = 12; at + 16 <= bytes.length;) {
          const size = view.getUint32(at + 4, true);
          if (text(at, 4) === 'fmt ') return view.getUint32(at + 12, true);
          at += 8 + size + (size & 1);
        }
      }
      return 0;
    },

    decoder(rate) {
      let decoder = this.decoders.get(rate);
      if (!decoder) {
        decoder = new OfflineAudioContext(1, 1, rate);
        this.decoders.set(rate, decoder);
      }
      return decoder;
    },

    twoChannels(buffer) {
      if (buffer.numberOfChannels <= 2) return buffer;
      const mix = new OfflineAudioContext(2, buffer.length, buffer.sampleRate);
      const source = new AudioBufferSourceNode(mix, {buffer});
      source.connect(mix.destination);
      source.start();
      return mix.startRendering();
    },

    decode(medium) {
      const bytes = this.files.get(medium);
      if (!bytes) {
        this.wanted.add(medium);
        return;
      }
      this.wanted.delete(medium);
      const rate = this.rateOf(bytes);
      this.decoder(rate >= 3000 && rate <= 384000 ? rate : 48000)
        .decodeAudioData(bytes.slice().buffer)
        .then((buffer) => this.twoChannels(buffer))
        .then(
          (buffer) => {
            const channels = buffer.numberOfChannels;
            const at = _ml_mixer_pcm_room(medium, buffer.length, channels, buffer.sampleRate) >>> 0;
            if (!at) return;
            for (let channel = 0; channel < channels; channel++) HEAPF32.set(buffer.getChannelData(channel), at / 4 + channel * buffer.length);
            _ml_mixer_pcm_filled(medium, 1);
          },
          () => _ml_mixer_pcm_filled(medium, 0));
    },
  },

  ml_mixer_keep_file__deps: ['$MLSounds'],
  ml_mixer_keep_file__sig: 'vipp',
  ml_mixer_keep_file: function(medium, bytes, size) {
    MLSounds.files.set(medium, HEAPU8.slice(bytes, bytes + size));
    if (MLSounds.wanted.has(medium)) MLSounds.decode(medium);
  },

  ml_mixer_decode__deps: ['$MLSounds', 'ml_mixer_pcm_room', 'ml_mixer_pcm_filled'],
  ml_mixer_decode: function(medium) {
    MLSounds.decode(medium);
  },

  ml_mixer_resume_on_input__deps: ['$emscriptenGetAudioObject'],
  ml_mixer_resume_on_input: function(handle) {
    const context = emscriptenGetAudioObject(handle);
    // Pages may only start sound after the viewer touches them.
    const resume = () => {
      if (context.state !== 'running') context.resume();
    };
    for (const kind of ['pointerdown', 'keydown']) addEventListener(kind, resume, {capture: true});
  },
});
