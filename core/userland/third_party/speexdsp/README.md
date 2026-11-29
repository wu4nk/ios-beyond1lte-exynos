# speexdsp (echo canceller and preprocessor)

From AOSP/LineageOS `external/speex` (`libspeexdsp`), unchanged: the acoustic echo canceller (`mdf.c`), the
preprocessor (`preprocess.c`: noise suppression and residual echo suppression) and the FFT they use. BSD-style
license, see `COPYING`. `src/config.h` is ours (float, KISS FFT). Used by `userland/src/voice_call.c` for a VoLTE call's
uplink when the plug-in plays the far end itself.
