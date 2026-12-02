# Writes one small synthetic WAV (a 220 Hz tone, 0.5 s, 16-bit mono) for the shell self-test's source folder.
# Synthetic material only: no sample library is ever used in CI.
import math, os, struct, sys
d = os.path.join(sys.argv[1], "Keys"); os.makedirs(d, exist_ok=True)
pcm = b"".join(struct.pack("<h", int(12000 * math.sin(2 * math.pi * 220 * i / 48000))) for i in range(24000))
hdr = b"RIFF" + struct.pack("<I", 36 + len(pcm)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, 48000, 96000, 2, 16) + b"data" + struct.pack("<I", len(pcm))
open(os.path.join(d, "tone-220.wav"), "wb").write(hdr + pcm)
