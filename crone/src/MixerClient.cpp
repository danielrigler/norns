//
// Created by emb on 11/28/18.
//

#include "MixerClient.h"
#include "Commands.h"
#include "Utilities.h"

#include "effects/CompressorParams.h"
#include "effects/ReverbParams.h"

#include "Tape.h"

#include "oracle.h"

using namespace crone;

MixerClient::MixerClient()
    : Client<6, 6>("crone") {
    vuPoll = std::make_unique<Poll>("vu");
    vuPoll->setCallback([this](const char *path) {
        o_poll_callback_vu(
            (uint8_t)(64 * this->inPeak[0].getPos()),
            (uint8_t)(64 * this->inPeak[1].getPos()),
            (uint8_t)(64 * this->outPeak[0].getPos()),
            (uint8_t)(64 * this->outPeak[1].getPos()),
            (uint8_t)(64 * this->engPeak[0].getPos()),
            (uint8_t)(64 * this->engPeak[1].getPos()),
            (uint8_t)(64 * this->monPeak[0].getPos()),
            (uint8_t)(64 * this->monPeak[1].getPos()),
            (uint8_t)(64 * this->cutPeak[0].getPos()),
            (uint8_t)(64 * this->cutPeak[1].getPos()),
            (uint8_t)(64 * this->tapePeak[0].getPos()),
            (uint8_t)(64 * this->tapePeak[1].getPos()));
    });
    vuPoll->setPeriod(50);

    tapePoll = std::make_unique<Poll>("tape");
    tapePoll->setCallback([this](const char *path) {
        auto s = this->getTapeStatus();
        o_poll_callback_tape_status(
            s.play_state, s.play_pos_s, s.play_len_s,
            s.rec_state, s.rec_pos_s, s.loop_enabled);

        // detect file-close edges so we notify matron only after drain/close is complete
        static bool prevRecHasFile = false;
        static bool prevPlayHasFile = false;

        bool playHasFile = (s.play_state != 0);
        bool recHasFile = (s.rec_state != 0);

        if (prevRecHasFile && !recHasFile) {
            o_poll_callback_tape_file(1); // rec close
        }
        if (prevPlayHasFile && !playHasFile) {
            o_poll_callback_tape_file(0); // play close
        }

        prevRecHasFile = recHasFile;
        prevPlayHasFile = playHasFile;
    });
    tapePoll->setPeriod(50);
}

void MixerClient::process(jack_nframes_t numFrames) {

    Commands::mixerCommands.handlePending(this);

    float peak[2];
    const auto meter = [&peak](PeakMeter(&m)[2], float gain) {
        m[0].update(peak[0] * gain);
        m[1].update(peak[1] * gain);
    };

    bus.adc_source.setFrom(source[SourceAdc], numFrames, smoothLevels.adc, peak);
    meter(inPeak, 1.f);
    bus.cut_source.setFrom(source[SourceCut], numFrames, smoothLevels.cut, peak);
    meter(cutPeak, 1.f);
    bus.ext_source.setFrom(source[SourceExt], numFrames, smoothLevels.ext, peak);
    meter(engPeak, 1.f);
    bus.adc_monitor.stereoMixFrom(bus.adc_source, numFrames, staticLevels.monitor_mix, peak);
    meter(monPeak, smoothLevels.monitor.getTarget());

    bus.ins_in.clear();
    bus.tape.clear();
    peak[0] = peak[1] = 0.f;
    if (tape.playbackHasFile()) {
        float *dst[2] = {bus.tape.buf[0], bus.tape.buf[1]};
        tape.reader.process(dst, numFrames);
        bus.tape.setFrom(dst, numFrames, smoothLevels.tape, peak);
        bus.ins_in.addFrom(bus.tape, numFrames);
    }
    meter(tapePeak, 1.f);

    // mix ADC->cut, ext->cut, tape->cut
    bus.cut_sink.clear();
    bus.cut_sink.mixFrom(bus.adc_source, numFrames, smoothLevels.adc_cut);
    bus.cut_sink.mixFrom(bus.ext_source, numFrames, smoothLevels.ext_cut);
    bus.cut_sink.mixFrom(bus.tape, numFrames, smoothLevels.tape_cut);

    StereoBus &dac = processFx(numFrames);

    // perform  output
    dac.mixTo(sink[SinkId::SinkDac], numFrames, smoothLevels.dac, peak);
    meter(outPeak, 1.f);
    bus.cut_sink.copyTo(sink[SinkId::SinkCut], numFrames);
    bus.adc_source.copyTo(sink[SinkId::SinkExt], numFrames);

    // process tape record
    if (tape.isWriting()) {
        dac.fill(numFrames);
        const float *src[2] = {dac.buf[0], dac.buf[1]};
        tape.writer.process(src, numFrames);
    }
}

void MixerClient::setSampleRate(jack_nframes_t sr) {
    smoothLevels.setSampleRate(sr);
    tape.setSampleRate(static_cast<float>(sr));
    comp.init(sr);
    reverb.init(sr);
    setFxDefaults();
}

MixerClient::StereoBus &MixerClient::processFx(size_t numFrames) {
    const int count = static_cast<int>(numFrames);
    if (enabled.reverb) { // process aux
        bus.aux_in.clear();
        bus.aux_in.mixFrom(bus.adc_monitor, numFrames, smoothLevels.monitor_aux);
        bus.aux_in.mixFrom(bus.cut_source, numFrames, smoothLevels.cut_aux);
        bus.aux_in.mixFrom(bus.ext_source, numFrames, smoothLevels.ext_aux);
        bus.aux_in.mixFrom(bus.tape, numFrames, smoothLevels.tape_aux);
        bus.aux_out.silent = bus.aux_in.silent && reverb.sleeping();
        if (!bus.aux_out.silent) {
            bus.aux_in.fill(numFrames);
            float *in[2] = {bus.aux_in.buf[0], bus.aux_in.buf[1]};
            float *out[2] = {bus.aux_out.buf[0], bus.aux_out.buf[1]};
            reverb.processBlock(in, out, count, bus.aux_in.silent);
        }
        bus.ins_in.mixFrom(bus.aux_out, numFrames, smoothLevels.aux);
    }

    // mix to insert bus
    bus.ins_in.mixFrom(bus.adc_monitor, numFrames, smoothLevels.monitor);
    bus.ins_in.addFrom(bus.cut_source, numFrames);
    bus.ins_in.addFrom(bus.ext_source, numFrames);

    if (!enabled.comp || (bus.ins_in.silent && comp.idle())) { // bypass_insert
        if (enabled.comp) {
            smoothLevels.ins_mix.skip(numFrames);
        }
        return bus.ins_in;
    }
    bus.ins_in.fill(numFrames);
    float *in[2] = {bus.ins_in.buf[0], bus.ins_in.buf[1]};
    float *out[2] = {bus.ins_out.buf[0], bus.ins_out.buf[1]};
    comp.processBlock(in, out, count);
    // apply insert wet/dry
    bus.dac_sink.xfade(bus.ins_in, bus.ins_out, numFrames, smoothLevels.ins_mix);
    return bus.dac_sink;
}

void MixerClient::handleCommand(Commands::CommandPacket *p) {
    switch (p->id) {
    case Commands::Id::SET_LEVEL_ADC:
        smoothLevels.adc.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_DAC:
        smoothLevels.dac.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_EXT:
        smoothLevels.ext.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_EXT_AUX:
        smoothLevels.ext_aux.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_CUT_MASTER:
        smoothLevels.cut.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_AUX_DAC:
        smoothLevels.aux.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_MONITOR:
        smoothLevels.monitor.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_MONITOR_AUX:
        smoothLevels.monitor_aux.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_INS_MIX:
        smoothLevels.ins_mix.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_MONITOR_MIX:
        if (p->idx_0 < 0 || p->idx_0 > 3) {
            return;
        }
        staticLevels.monitor_mix[p->idx_0] = p->value;
        break;
    case Commands::Id::SET_LEVEL_TAPE:
        smoothLevels.tape.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_TAPE_AUX:
        smoothLevels.tape_aux.setTarget(p->value);
        break;
    case Commands::Id::SET_PARAM_REVERB:
        reverb.getUi().setParamValue(p->idx_0, p->value);
        break;
    case Commands::Id::SET_PARAM_COMPRESSOR:
        comp.getUi().setParamValue(p->idx_0, p->value);
        break;
    case Commands::Id::SET_ENABLED_REVERB:
        enabled.reverb = p->value > 0.f;
        break;
    case Commands::Id::SET_ENABLED_COMPRESSOR:
        enabled.comp = p->value > 0.f;
        break;

        //-- softcut routing
    case Commands::Id::SET_LEVEL_ADC_CUT:
        smoothLevels.adc_cut.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_EXT_CUT:
        smoothLevels.ext_cut.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_TAPE_CUT:
        smoothLevels.tape_cut.setTarget(p->value);
        break;
    case Commands::Id::SET_LEVEL_CUT_AUX:
        smoothLevels.cut_aux.setTarget(p->value);
        break;
    default:;
        ;
    }
}

// state constructors
MixerClient::SmoothLevelList::SmoothLevelList() {
    adc.setTarget(1.f);
    dac.setTarget(1.f);
    ext.setTarget(1.f);
    cut.setTarget(1.f);
    monitor.setTarget(1.f);
    tape.setTarget(0.f);
    adc_cut.setTarget(0.f);
    ext_cut.setTarget(0.f);
    tape_cut.setTarget(0.f);
    monitor_aux.setTarget(0.f);
    cut_aux.setTarget(0.f);
    ext_aux.setTarget(0.f);
    tape_aux.setTarget(0.f);
    aux.setTarget(0.f);
    ins_mix.setTarget(0.f);
}

void MixerClient::SmoothLevelList::setSampleRate(float sr) {
    adc.setSampleRate(sr);
    dac.setSampleRate(sr);
    ext.setSampleRate(sr);
    cut.setSampleRate(sr);
    monitor.setSampleRate(sr);
    tape.setSampleRate(sr);
    adc_cut.setSampleRate(sr);
    ext_cut.setSampleRate(sr);
    tape_cut.setSampleRate(sr);
    monitor_aux.setSampleRate(sr);
    cut_aux.setSampleRate(sr);
    ext_aux.setSampleRate(sr);
    tape_aux.setSampleRate(sr);
    aux.setSampleRate(sr);
    ins_mix.setSampleRate(sr);
}

MixerClient::StaticLevelList::StaticLevelList() {
    for (auto &f : monitor_mix) {
        f = 0.5f;
    }
}

MixerClient::EnabledList::EnabledList() {
    comp = false;
    reverb = false;
}

void MixerClient::setFxDefaults() {
    comp.getUi().setParamValue(CompressorParam::RATIO, 4.0);
    comp.getUi().setParamValue(CompressorParam::THRESHOLD, -12.f);
    comp.getUi().setParamValue(CompressorParam::ATTACK, 0.005);
    comp.getUi().setParamValue(CompressorParam::RELEASE, 0.08);
    comp.getUi().setParamValue(CompressorParam::GAIN_PRE, 0.0);
    comp.getUi().setParamValue(CompressorParam::GAIN_POST, 4.0);
    reverb.getUi().setParamValue(ReverbParam::PRE_DEL, 20);
    reverb.getUi().setParamValue(ReverbParam::LF_FC, 555);
    reverb.getUi().setParamValue(ReverbParam::LOW_RT60, 4.7);
    reverb.getUi().setParamValue(ReverbParam::MID_RT60, 2.3);
    reverb.getUi().setParamValue(ReverbParam::HF_DAMP, 6666);
}
