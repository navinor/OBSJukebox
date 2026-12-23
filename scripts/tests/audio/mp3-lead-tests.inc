static void mp3LeadTest() {
    struct Fixture {
        char const* path;
        ma_uint32 rate, lead;
        char const* label;
    };

    Fixture const fixtures[] = {
        {"artifacts/audio-tests/long.mp3",
         48000,
         2257,
         "an Info header delays the first audio by its frame and the encoder delay"},
        {"artifacts/audio-tests/long-vbr.mp3",
         48000,
         1105,
         "a Xing header delays the first audio by the encoder delay"},
        {"artifacts/audio-tests/long-44k.mp3",
         44100,
         2257,
         "a 44.1 kHz Info header keeps its native delay"},
        {"artifacts/audio-tests/long-22k.mp3",
         22050,
         3659,
         "an MPEG-2 Info header counts its 576-sample frame"},
        {"artifacts/audio-tests/long-8k.mp3",
         8000,
         10086,
         "a lead longer than the decoder's window stays whole"},
        {"artifacts/audio-tests/long-noxing.mp3", 48000, 0, "an untagged MP3 keeps its timing"},
    };
    std::vector<float> ours, theirs;
    auto reference = [&](ma_decoder& plain,
                         ma_uint32 decRate,
                         ma_uint64 frame,
                         size_t zeros,
                         double initialPhase,
                         size_t outFrames) {
        theirs.assign(outFrames * 2, 0.f);
        if (decRate == 48000 && initialPhase == 0) {
            if (outFrames <= zeros) return true;
            return ma_decoder_seek_to_pcm_frame(&plain, frame) == MA_SUCCESS &&
                ma_decoder_read_pcm_frames(
                    &plain, theirs.data() + zeros * 2, outFrames - zeros, nullptr
                ) == MA_SUCCESS;
        }
        double const step = double(decRate) / 48000.;
        size_t const totalSrc = size_t(std::ceil(initialPhase + double(outFrames) * step)) + 2;
        std::vector<float> src(totalSrc * 2, 0.f);
        if (totalSrc > zeros) {
            if (ma_decoder_seek_to_pcm_frame(&plain, frame) != MA_SUCCESS) return false;
            ma_uint64 got = 0;
            if (ma_decoder_read_pcm_frames(&plain, src.data() + zeros * 2, totalSrc - zeros, &got) !=
                MA_SUCCESS)
                return false;
            src.resize((zeros + size_t(got)) * 2);
        }
        size_t const available = src.size() / 2;
        for (size_t i = 0; i < outFrames; ++i) {
            double const p = initialPhase + double(i) * step;
            auto const at = size_t(p);
            double const blend = p - double(at);
            for (size_t ch = 0; ch < 2; ++ch) {
                float const a = at < available ? src[at * 2 + ch] : 0.f;
                float const b = at + 1 < available ? src[(at + 1) * 2 + ch] : a;
                theirs[i * 2 + ch] = float(double(a) + (double(b) - double(a)) * blend);
            }
        }
        return true;
    };
    auto matchesRef = [&](ma_uint32 decRate) {
        if (decRate == 48000) return ours == theirs;
        if (ours.size() != theirs.size()) return false;
        for (size_t i = 0; i < ours.size(); ++i)
            if (std::abs(ours[i] - theirs[i]) > 1e-6f) return false;
        return true;
    };
    for (auto const& [path, rate, lead, label] : fixtures) {
        Decoder decoder;
        if (!decoder.open(path)) {
            check(false, label);
            continue;
        }
        ma_uint32 const decRate = decoder.testSampleRate();
        auto config = ma_decoder_config_init(ma_format_f32, 2, decRate);
        config.seekPointCount = 2048;
        ma_decoder plain{};
        if (ma_decoder_init_file(path, &config, &plain) != MA_SUCCESS) {
            check(false, label);
            continue;
        }
        size_t const outLead = size_t(std::ceil(double(lead) * 48000. / double(decRate)));
        ours.assign((outLead + 4800) * 2, -1.f);
        bool sought = decoder.seek(0), starved = false;
        for (size_t at = 0; sought && at < outLead + 4800; at += 480) {
            size_t const count = std::min<size_t>(480, outLead + 4800 - at);
            decoder.render(ours.data() + at * 2, count, 1.);
            starved |= decoder.starvedBeforeEnd();
        }
        check(
            sought && !starved && reference(plain, decRate, 0, lead, 0., outLead + 4800) &&
                matchesRef(decRate),
            label
        );

        if (lead) {
            auto playsFrom = [&](double seconds, double from, bool played) {
                Decoder fresh;
                ma_decoder freshReference{};
                if (!fresh.open(path) ||
                    ma_decoder_init_file(path, &config, &freshReference) != MA_SUCCESS)
                    return false;
                bool good = true;
                if (from >= 0) {
                    ours.assign(480 * 2, 0.f);
                    good = fresh.seek(from);
                    if (played) fresh.render(ours.data(), 480, 1.);
                }
                double const songFrame = seconds * double(decRate);
                size_t const zeros = lead - size_t(songFrame);
                double const initialPhase = songFrame - std::floor(songFrame);
                size_t const outZeros =
                    size_t(std::ceil((double(zeros) - initialPhase) * 48000. / double(decRate)));
                good &= fresh.seek(seconds);
                ours.assign((outZeros + 4800) * 2, -1.f);
                for (size_t at = 0; good && at < outZeros + 4800; at += 480) {
                    size_t const count = std::min<size_t>(480, outZeros + 4800 - at);
                    fresh.render(ours.data() + at * 2, count, 1.);
                    good &= !fresh.starvedBeforeEnd();
                }
                good &= reference(freshReference, decRate, 0, zeros, initialPhase, outZeros + 4800) &&
                    matchesRef(decRate);
                ma_decoder_uninit(&freshReference);
                return good;
            };
            bool inside = playsFrom(0, 10, false) && playsFrom(0.015625, -1, false) &&
                playsFrom(0.015625, 0, true);
            if (lead > 9000) inside &= playsFrom(0.1875, 0, true) && playsFrom(0.140625, 0, true);
            check(inside, (std::string(label) + ", a seek into the lead plays the rest of it").c_str());
        }

        // A fresh pair per position keeps the resampler's history identical on both sides.
        bool positioned = decoder.testLeadFrames() == lead &&
            decRate == (rate >= 32000 && rate <= 48000 ? rate : 48000u);
        Decoder::testIndexFailsOnNextOpen = true;
        Decoder unindexed;
        positioned &= unindexed.open(path) && unindexed.testLeadFrames() == lead;
        for (double t : {1., 30.}) {
            Decoder fresh;
            ma_decoder freshReference{};
            bool const opened = fresh.open(path) &&
                ma_decoder_init_file(path, &config, &freshReference) == MA_SUCCESS;
            positioned &= opened;
            if (!opened) continue;
            ours.assign(4800 * 2, 0.f);
            positioned &= fresh.seek(t);
            fresh.render(ours.data(), 4800, 1.);
            positioned &= std::abs(fresh.position - (t + .1)) < 1e-9;
            positioned &=
                reference(freshReference, decRate, ma_uint64(t * double(decRate)) - lead, 0, 0., 4800);
            positioned &= matchesRef(decRate);
            ma_decoder_uninit(&freshReference);
        }
        if (rate == 48000) {
            Decoder window;
            ma_decoder windowReference{};
            bool const opened = window.open(path) &&
                ma_decoder_init_file(path, &config, &windowReference) == MA_SUCCESS;
            positioned &= opened;
            if (opened) {
                ours.assign(4800 * 2, -1.f);
                positioned &= window.seek(30);
                window.render(ours.data(), 4800, 1.);
                ours.assign(480 * 2, 0.f);
                positioned &= window.seek(30.0625);
                window.render(ours.data(), 480, 1.);
                positioned &=
                    reference(windowReference, decRate, ma_uint64(30.0625 * 48000) - lead, 0, 0., 480);
                positioned &= ours == theirs;
                ma_decoder_uninit(&windowReference);
            }
        }
        check(positioned, (std::string(label) + ", at the game's song time").c_str());

        if (lead) {
            ma_uint64 const length = decoder.testLengthFrames();
            double const r = double(decRate);
            bool const guarded = decoder.hasAudioAt(double(length - 4000) / r) &&
                !decoder.hasAudioAt(double(length + lead) / r) &&
                decoder.seek((double(length) + lead / 2.) / r) &&
                !decoder.seek((double(length + lead) + 480) / r);
            check(guarded, (std::string(label) + ", the end guard includes the delay").c_str());
        }
        ma_decoder_uninit(&plain);
    }
}
