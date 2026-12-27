"""Use Silero VAD to keep film sound effects out of the caption decoder."""


FRAME = 512
CONTEXT = 64
VOICE_START_THRESHOLD = 0.38
VOICE_START_FRAMES = 2
VOICE_KEEP_THRESHOLD = 0.25
VOICE_THRESHOLD = VOICE_START_THRESHOLD
MAX_PAUSE_FRAMES = 15
PADDING = 5 * FRAME


class SpeechActivity:
    def __init__(self, path):
        import numpy as np
        import onnxruntime as ort

        self.np = np
        self.rate = np.array(16000, dtype=np.int64)
        options = ort.SessionOptions()
        options.intra_op_num_threads = 1
        options.inter_op_num_threads = 1
        self.session = ort.InferenceSession(str(path), options, providers=["CPUExecutionProvider"])

    def bounds(self, audio):
        spans = self.segments(audio, max_pause_frames=None)
        return spans[0] if spans else None

    def scores(self, audio):
        """Score every frame with continuous context and recurrent state."""
        frame = self.np.zeros((1, CONTEXT + FRAME), dtype=self.np.float32)
        state = self.np.zeros((2, 1, 128), dtype=self.np.float32)
        scores = []
        for offset in range(0, audio.size, FRAME):
            samples = audio[offset:offset + FRAME]
            frame[0, :CONTEXT] = frame[0, -CONTEXT:]
            frame[0, CONTEXT:] = 0
            frame[0, CONTEXT:CONTEXT + samples.size] = samples
            score, state = self.session.run(
                ["output", "stateN"], {"input": frame, "state": state, "sr": self.rate}
            )
            scores.append((offset, float(score.item())))
        return scores

    def segments_with_scores(self, audio, max_pause_frames=MAX_PAUSE_FRAMES):
        spans = []
        frame_scores = []
        first = None
        last = consecutive = pause = 0
        for offset, score in self.scores(audio):
            frame_scores.append(score)
            if first is None:
                consecutive = consecutive + 1 if score >= VOICE_START_THRESHOLD else 0
                if consecutive >= VOICE_START_FRAMES:
                    first = offset - (VOICE_START_FRAMES - 1) * FRAME
                    last = min(audio.size, offset + FRAME)
            elif score >= VOICE_KEEP_THRESHOLD:
                pause = 0
                last = min(audio.size, offset + FRAME)
            elif max_pause_frames is not None:
                pause += 1
                if pause >= max_pause_frames:
                    spans.append((first, last))
                    first = None
                    consecutive = pause = 0
        if first is not None:
            spans.append((first, last))
        return spans, frame_scores

    def segments(self, audio, max_pause_frames=MAX_PAUSE_FRAMES):
        return self.segments_with_scores(audio, max_pause_frames)[0]

    def cut(self, audio, bounds):
        if bounds is None:
            return audio[:0]
        first, last = bounds
        return audio[max(0, first - PADDING):last + PADDING]

    def trim(self, audio):
        return self.cut(audio, self.bounds(audio))
