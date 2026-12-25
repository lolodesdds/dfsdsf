#include <juce_audio_utils/juce_audio_utils.h>
#include "Engine.h"

using APVTS = juce::AudioProcessorValueTreeState;
static const juce::StringArray noteNames { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" };
static const juce::StringArray scaleNames { "Major","Minor","Harmonic Minor","Chromatic","Major Penta","Minor Penta","Custom" };
static const uint16_t scaleMasks[] = { 0xAB5, 0x5AD, 0x9AD, 0xFFF, 0x295, 0x4A9 };

//==============================================================================
class DefkaProcessor : public juce::AudioProcessor {
public:
    APVTS state;
    static constexpr int H = 512;
    std::atomic<float> histIn[H], histOut[H];
    std::atomic<int> histPos { 0 };

    DefkaProcessor() : AudioProcessor(BusesProperties().withInput("In", juce::AudioChannelSet::stereo(), true)
                                                       .withOutput("Out", juce::AudioChannelSet::stereo(), true)),
                       state(*this, nullptr, "DefkaTune", layout()) {
        for (int i = 0; i < H; ++i) { histIn[i] = -1.f; histOut[i] = -1.f; }
    }
    static APVTS::ParameterLayout layout() {
        APVTS::ParameterLayout l;
        auto num = [&](const char* id, const char* name, float lo, float hi, float step, float def) {
            l.add(std::make_unique<juce::AudioParameterFloat>(juce::ParameterID { id, 1 }, name, juce::NormalisableRange<float>(lo, hi, step), def));
        };
        auto choice = [&](const char* id, const char* name, juce::StringArray items, int def) {
            l.add(std::make_unique<juce::AudioParameterChoice>(juce::ParameterID { id, 1 }, name, items, def));
        };
        choice("key", "Key", noteNames, 0);
        choice("scale", "Scale", scaleNames, 1);
        choice("range", "Voice", { "Low", "Mid", "High" }, 1);
        num("retune", "Retune ms", 0, 400, 1, 15);
        num("humanize", "Humanize", 0, 100, 1, 0);
        num("vibrato", "Vibrato", 0, 100, 1, 40);
        num("amount", "Amount", 0, 100, 1, 100);
        num("flex", "Flex", 0, 100, 1, 0);
        num("detune", "Detune ct", -100, 100, 1, 0);
        num("transpose", "Transpose", -12, 12, 1, 0);
        num("formant", "Formant", -12, 12, 0.1f, 0);
        num("ref", "A4 Hz", 415, 465, 0.1f, 440);
        num("mix", "Mix", 0, 100, 1, 100);
        num("gain", "Output dB", -18, 18, 0.1f, 0);
        l.add(std::make_unique<juce::AudioParameterBool>(juce::ParameterID { "midi", 1 }, "MIDI Notes", false));
        for (int i = 0; i < 12; ++i)
            l.add(std::make_unique<juce::AudioParameterBool>(juce::ParameterID { "n" + juce::String(i), 1 }, "Note " + noteNames[i], true));
        return l;
    }
    float v(const juce::String& id) const { return state.getRawParameterValue(id)->load(); }
    void set(const juce::String& id, float value) {
        if (auto* p = state.getParameter(id)) {
            p->beginChangeGesture(); p->setValueNotifyingHost(p->convertTo0to1(value)); p->endChangeGesture();
        }
    }
    // bit i = pitch class i (0 = C)
    int activeNotes() const {
        const int key = (int)v("key"), scale = (int)v("scale");
        int mask = 0;
        for (int i = 0; i < 12; ++i) {
            const bool on = scale == 6 ? v("n" + juce::String(i)) > 0.5f : ((scaleMasks[scale] >> ((i - key + 12) % 12)) & 1) != 0;
            if (on) mask |= 1 << i;
        }
        return mask;
    }
    void toggleNote(int pc) {
        const int mask = activeNotes() ^ (1 << pc);
        for (int i = 0; i < 12; ++i) set("n" + juce::String(i), (float)((mask >> i) & 1));
        set("scale", 6);
    }

    void prepareToPlay(double sr, int) override {
        engine.prepare(sr); setLatencySamples(engine.getLatency()); counter = 0; hop = juce::jmax(1, (int)(sr / 60.0));
    }
    void releaseResources() override {}
    void reset() override { engine.reset(); std::fill(std::begin(engine.held), std::end(engine.held), false); }
    bool isBusesLayoutSupported(const BusesLayout& l) const override {
        const auto o = l.getMainOutputChannelSet();
        return o == l.getMainInputChannelSet() && (o == juce::AudioChannelSet::mono() || o == juce::AudioChannelSet::stereo());
    }
    void processBlock(juce::AudioBuffer<float>& buf, juce::MidiBuffer& midi) override {
        juce::ScopedNoDenormals noDenormals;
        auto& p = engine.p;
        p.key = 0; p.scaleMask = (uint16_t)activeNotes(); p.range = (int)v("range");
        p.retuneMs = v("retune"); p.humanize = v("humanize"); p.vibrato = v("vibrato"); p.amount = v("amount"); p.flex = v("flex");
        p.detune = v("detune"); p.transpose = v("transpose"); p.formant = v("formant"); p.refA4 = v("ref");
        p.mix = v("mix"); p.gainDb = v("gain"); p.midiMode = v("midi") > 0.5f;

        const bool stereo = buf.getNumChannels() > 1;
        auto* L = buf.getWritePointer(0);
        auto* R = stereo ? buf.getWritePointer(1) : nullptr;
        auto it = midi.begin();
        for (int i = 0; i < buf.getNumSamples(); ++i) {
            for (; it != midi.end() && (*it).samplePosition <= i; ++it) {
                const auto m = (*it).getMessage();
                if (m.isNoteOn()) engine.held[m.getNoteNumber()] = true;
                else if (m.isNoteOff()) engine.held[m.getNoteNumber()] = false;
                else if (m.isAllNotesOff() || m.isAllSoundOff()) std::fill(std::begin(engine.held), std::end(engine.held), false);
            }
            float l = L[i], r = stereo ? R[i] : l;
            engine.tick(l, r);
            L[i] = l; if (stereo) R[i] = r;
            if (++counter >= hop) {
                counter = 0;
                const int w = histPos.load();
                histIn[w] = engine.frame().in; histOut[w] = engine.frame().out;
                histPos = (w + 1) % H;
            }
        }
        midi.clear();
    }
    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "Defka Tune"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.1; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock& d) override {
        if (auto xml = state.copyState().createXml()) copyXmlToBinary(*xml, d);
    }
    void setStateInformation(const void* data, int size) override {
        if (auto xml = getXmlFromBinary(data, size)) state.replaceState(juce::ValueTree::fromXml(*xml));
    }
private:
    defka::Engine engine;
    int counter = 0, hop = 800;
};

//==============================================================================
namespace col {
    const juce::Colour bg(0xff03050b), deep(0xff0a1a3f), blue(0xff1f6bff), cyan(0xff39e6ff), pale(0xffc9f4ff);
}

struct DefkaLook : juce::LookAndFeel_V4 {
    DefkaLook() {
        setColour(juce::Slider::textBoxTextColourId, col::pale);
        setColour(juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        setColour(juce::ComboBox::backgroundColourId, col::deep.withAlpha(0.8f));
        setColour(juce::ComboBox::outlineColourId, col::blue);
        setColour(juce::ComboBox::textColourId, col::pale);
        setColour(juce::ComboBox::arrowColourId, col::cyan);
        setColour(juce::PopupMenu::backgroundColourId, col::deep);
        setColour(juce::PopupMenu::highlightedBackgroundColourId, col::blue);
        setColour(juce::TextButton::buttonColourId, col::deep.withAlpha(0.8f));
        setColour(juce::TextButton::buttonOnColourId, col::blue);
        setColour(juce::TextButton::textColourOffId, col::pale);
        setColour(juce::TextButton::textColourOnId, juce::Colours::white);
    }
    void drawRotarySlider(juce::Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, juce::Slider&) override {
        auto area = juce::Rectangle<int>(x, y, w, h).toFloat().reduced(5);
        const float r = juce::jmin(area.getWidth(), area.getHeight()) * 0.5f, cx = area.getCentreX(), cy = area.getCentreY();
        const float a = a0 + pos * (a1 - a0);
        juce::Path track, value;
        track.addCentredArc(cx, cy, r, r, 0, a0, a1, true);
        value.addCentredArc(cx, cy, r, r, 0, a0, a, true);
        g.setColour(col::deep);
        g.strokePath(track, juce::PathStrokeType(4.0f));
        g.setColour(col::cyan.withAlpha(0.22f));
        g.strokePath(value, juce::PathStrokeType(10.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        g.setGradientFill(juce::ColourGradient(col::blue, cx - r, cy + r, col::cyan, cx + r, cy - r, false));
        g.strokePath(value, juce::PathStrokeType(4.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        const float k = r * 0.72f;
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff17306b), cx, cy - k, col::bg, cx, cy + k, false));
        g.fillEllipse(cx - k, cy - k, 2 * k, 2 * k);
        g.setColour(col::pale);
        g.drawLine({ { cx + std::sin(a) * k * 0.35f, cy - std::cos(a) * k * 0.35f },
                     { cx + std::sin(a) * k * 0.9f,  cy - std::cos(a) * k * 0.9f } }, 3.0f);
    }
};

//==============================================================================
class DefkaEditor : public juce::AudioProcessorEditor, private juce::Timer {
public:
    explicit DefkaEditor(DefkaProcessor& p) : AudioProcessorEditor(p), proc(p) {
        setLookAndFeel(&look);
        const char* ids[]    = { "retune","humanize","vibrato","flex","amount","detune","transpose","formant","ref","mix","gain" };
        const char* titles[] = { "RETUNE","HUMANIZE","VIBRATO","FLEX","AMOUNT","DETUNE","TRANSPOSE","FORMANT","A4 REF","MIX","OUTPUT" };
        for (int i = 0; i < 11; ++i) {
            auto& s = knobs[i];
            s.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
            s.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 70, 16);
            addAndMakeVisible(s);
            knobAtt[i] = std::make_unique<APVTS::SliderAttachment>(p.state, ids[i], s);
            s.setDoubleClickReturnValue(true, p.state.getParameter(ids[i])->convertFrom0to1(p.state.getParameter(ids[i])->getDefaultValue()));
            labels[i].setText(titles[i], juce::dontSendNotification);
            labels[i].setJustificationType(juce::Justification::centred);
            labels[i].setColour(juce::Label::textColourId, col::cyan);
            addAndMakeVisible(labels[i]);
        }
        const char* boxIds[] = { "key", "scale", "range" };
        for (int i = 0; i < 3; ++i) {
            boxes[i].addItemList(p.state.getParameter(boxIds[i])->getAllValueStrings(), 1);
            addAndMakeVisible(boxes[i]);
            boxAtt[i] = std::make_unique<APVTS::ComboBoxAttachment>(p.state, boxIds[i], boxes[i]);
        }
        midiButton.setButtonText("MIDI NOTES");
        midiButton.setClickingTogglesState(true);
        addAndMakeVisible(midiButton);
        midiAtt = std::make_unique<APVTS::ButtonAttachment>(p.state, "midi", midiButton);

        const char* names[] = { "NATURAL", "MELODIC", "TRAP", "HARD TUNE" };
        const float values[4][4] = { { 90, 60, 100, 25 }, { 40, 30, 70, 0 }, { 8, 0, 20, 0 }, { 0, 0, 0, 0 } };
        for (int i = 0; i < 4; ++i) {
            presets[i].setButtonText(names[i]);
            addAndMakeVisible(presets[i]);
            const float a = values[i][0], b = values[i][1], c = values[i][2], d = values[i][3];
            presets[i].onClick = [this, a, b, c, d] {
                proc.set("retune", a); proc.set("humanize", b); proc.set("vibrato", c); proc.set("flex", d); proc.set("amount", 100);
            };
        }
        juce::Random rnd(7);
        for (auto& s : bits) s = { rnd.nextFloat(), rnd.nextFloat(), 0.3f + rnd.nextFloat(), rnd.nextFloat() * 6.28f };
        setSize(900, 620);
        startTimerHz(40);
    }
    ~DefkaEditor() override { setLookAndFeel(nullptr); }

    void resized() override {
        for (int i = 0; i < 3; ++i) boxes[i].setBounds(310 + i * 130, 28, 120, 28);
        midiButton.setBounds(720, 28, 155, 28);
        for (int i = 0; i < 4; ++i) presets[i].setBounds(25, 100 + i * 42, 150, 32);
        for (int i = 0; i < 11; ++i) {
            const int w = 850 / 11, x = 25 + i * w;
            labels[i].setBounds(x - 4, 505, w + 8, 18);
            knobs[i].setBounds(x, 523, w, 85);
        }
    }

    void mouseDown(const juce::MouseEvent& e) override {
        for (int pass = 0; pass < 2; ++pass)           // black keys first
            for (int i = 0; i < 12; ++i)
                if (isBlack(i) == (pass == 0) && keyRect(i).contains(e.position)) { proc.toggleNote(i); return; }
    }

    void paint(juce::Graphics& g) override {
        const float W = (float)getWidth(), H = (float)getHeight();
        const int pos = proc.histPos.load(), last = (pos + DefkaProcessor::H - 1) % DefkaProcessor::H;
        const float in = proc.histIn[last].load(), out = proc.histOut[last].load();
        glow += ((out >= 0 ? 1.0f : 0.0f) - glow) * 0.15f;

        g.setGradientFill(juce::ColourGradient(col::bg, 0, H, col::deep, W, 0, false));
        g.fillAll();
        halo(g, 450, 190, 260 + 30 * glow, col::blue.withAlpha(0.20f + 0.15f * glow));
        halo(g, 790, 130, 150, col::cyan.withAlpha(0.16f));
        // crescent moon
        juce::Path moon; moon.addEllipse(755, 92, 76, 76);
        g.setColour(col::pale.withAlpha(0.85f)); g.fillPath(moon);
        g.setColour(juce::Colour(0xff0a1838)); g.fillEllipse(737, 82, 72, 72);
        // speed lines
        for (int i = 0; i < 14; ++i) {
            const float y = 90 + i * 27.0f, x = std::fmod(i * 173.0f + t * (60 + i * 7), W + 300) - 150;
            g.setGradientFill(juce::ColourGradient(juce::Colours::transparentBlack, x, y, col::cyan.withAlpha(0.18f), x + 120, y, false));
            g.fillRect(x, y, 120.0f, 1.2f);
        }
        // petals and sparkles
        for (int i = 0; i < 60; ++i) {
            const auto& b = bits[i];
            const float x = std::fmod(b.x * W + std::sin(t * b.speed + b.phase) * 30 + t * 9 * b.speed, W);
            const float y = std::fmod(b.y * H + t * 22 * b.speed, H);
            const float a = 0.25f + 0.35f * (0.5f + 0.5f * std::sin(t * 2 * b.speed + b.phase));
            juce::Path s;
            if (i % 3 == 0) {
                const float z = 4 + 4 * b.speed;
                s.addStar({ x, y }, 4, z * 0.22f, z, t * 0.5f + b.phase);
                g.setColour(col::pale.withAlpha(a));
            } else {
                s.startNewSubPath(0, -7);
                s.quadraticTo(6, -2, 0, 7); s.quadraticTo(-6, -2, 0, -7);
                s.applyTransform(juce::AffineTransform::rotation(t * b.speed + b.phase).scaled(b.speed).translated(x, y));
                g.setColour((i % 2 ? col::cyan : col::blue).withAlpha(a));
            }
            g.fillPath(s);
        }
        // shimmering title
        const float sweep = std::fmod(t * 140, 700.0f) - 200;
        juce::ColourGradient shine(col::blue, sweep - 140, 0, col::blue, sweep + 140, 0, false);
        shine.addColour(0.5, juce::Colours::white); shine.addColour(0.25, col::cyan); shine.addColour(0.75, col::cyan);
        g.setGradientFill(shine);
        g.setFont(juce::Font(juce::FontOptions(44.0f, juce::Font::bold | juce::Font::italic)));
        g.drawText("DEFKA TUNE", 25, 18, 290, 48, juce::Justification::left);

        // note ring
        const juce::Point<float> c(450, 180);
        for (int i = 0; i < 72; ++i) {
            const float a = i * juce::MathConstants<float>::twoPi / 72, len = 6 + glow * 14 * (0.5f + 0.5f * std::sin(t * 6 + i * 0.7f));
            g.setColour(col::cyan.interpolatedWith(col::blue, 0.5f + 0.5f * std::sin(a + t)).withAlpha(0.85f));
            g.drawLine({ c.getPointOnCircumference(82, a), c.getPointOnCircumference(82 + len, a) }, 2.2f);
        }
        g.setColour(col::bg.withAlpha(0.75f)); g.fillEllipse(c.x - 76, c.y - 76, 152, 152);
        g.setColour(juce::Colours::white);
        g.setFont(juce::Font(juce::FontOptions(52.0f, juce::Font::bold)));
        const int n = (int)std::lround(out);
        g.drawText(out >= 0 ? noteNames[n % 12] + juce::String(n / 12 - 1) : juce::String("--"), 374, 140, 152, 62, juce::Justification::centred);
        g.setFont(15.0f); g.setColour(col::cyan);
        const int cents = in >= 0 ? (int)std::lround((in - std::round(in)) * 100) : 0;
        g.drawText((cents > 0 ? "+" : "") + juce::String(cents) + " ct", 374, 204, 152, 20, juce::Justification::centred);

        drawGraph(g, pos);
        drawKeys(g);
    }

private:
    struct Bit { float x, y, speed, phase; };
    DefkaProcessor& proc;
    DefkaLook look;
    juce::Slider knobs[11];
    juce::Label labels[11];
    juce::ComboBox boxes[3];
    juce::TextButton presets[4], midiButton;
    std::unique_ptr<APVTS::SliderAttachment> knobAtt[11];
    std::unique_ptr<APVTS::ComboBoxAttachment> boxAtt[3];
    std::unique_ptr<APVTS::ButtonAttachment> midiAtt;
    Bit bits[60];
    float t = 0, glow = 0, centreNote = 60;

    void timerCallback() override { t += 0.025f; repaint(); }
    static void halo(juce::Graphics& g, float x, float y, float r, juce::Colour c) {
        g.setGradientFill(juce::ColourGradient(c, x, y, c.withAlpha(0.0f), x + r, y, true));
        g.fillEllipse(x - r, y - r, 2 * r, 2 * r);
    }
    static bool isBlack(int pc) { return pc == 1 || pc == 3 || pc == 6 || pc == 8 || pc == 10; }
    static juce::Rectangle<float> keyRect(int pc) {
        const int white[] = { 0, 0, 1, 1, 2, 3, 3, 4, 4, 5, 5, 6 };
        const float x = 25, y = 445, w = 850.0f / 7;
        if (!isBlack(pc)) return { x + white[pc] * w, y, w - 3, 52 };
        return { x + (white[pc] + 1) * w - 28, y, 54, 31 };
    }
    void drawKeys(juce::Graphics& g) {
        const int mask = proc.activeNotes();
        for (int pass = 0; pass < 2; ++pass)
            for (int i = 0; i < 12; ++i) {
                if (isBlack(i) != (pass == 1)) continue;
                const auto r = keyRect(i);
                const bool on = ((mask >> i) & 1) != 0;
                g.setColour(on ? (isBlack(i) ? col::blue : col::cyan.withAlpha(0.85f)) : juce::Colour(isBlack(i) ? 0xff080c16 : 0xff1a2238));
                g.fillRoundedRectangle(r, 4);
                g.setColour(col::blue); g.drawRoundedRectangle(r, 4, 1);
                g.setColour(on && !isBlack(i) ? col::bg : col::pale);
                g.setFont(13.0f);
                g.drawText(noteNames[i], r.withTrimmedTop(r.getHeight() - 18), juce::Justification::centred);
            }
    }
    void drawGraph(juce::Graphics& g, int pos) {
        const juce::Rectangle<float> r(25, 285, 850, 150);
        g.setColour(col::bg.withAlpha(0.72f)); g.fillRoundedRectangle(r, 10);
        g.setColour(col::blue.withAlpha(0.6f)); g.drawRoundedRectangle(r, 10, 1.2f);
        const int H = DefkaProcessor::H, shown = 360;
        for (int i = H - 1; i >= H - 30; --i) {       // follow the singer
            const float v = proc.histOut[(pos + i) % H].load();
            if (v >= 0) { centreNote += (v - centreNote) * 0.08f; break; }
        }
        auto y = [&](float note) { return r.getCentreY() - (note - centreNote) * 11.0f; };
        const int mask = proc.activeNotes();
        g.saveState(); g.reduceClipRegion(r.toNearestInt());
        g.setFont(11.0f);
        for (int n = (int)centreNote - 8; n <= (int)centreNote + 8; ++n) {
            const bool on = n >= 0 && ((mask >> (n % 12)) & 1) != 0;
            g.setColour(col::blue.withAlpha(on ? 0.35f : 0.08f));
            g.fillRect(r.getX() + 34, y((float)n), r.getWidth() - 34, 1.0f);
            if (on) { g.setColour(col::pale.withAlpha(0.6f)); g.drawText(noteNames[n % 12] + juce::String(n / 12 - 1), (int)r.getX() + 6, (int)y((float)n) - 6, 30, 12, juce::Justification::left); }
        }
        auto trace = [&](std::atomic<float>* data, juce::Colour c, float width) {
            juce::Path p; bool pen = false;
            for (int i = 0; i < shown; ++i) {
                const float v = data[(pos + H - shown + i) % H].load();
                if (v < 0) { pen = false; continue; }
                const float x = r.getX() + 34 + i * (r.getWidth() - 40) / shown;
                if (pen) p.lineTo(x, y(v)); else p.startNewSubPath(x, y(v));
                pen = true;
            }
            g.setColour(c.withAlpha(0.2f)); g.strokePath(p, juce::PathStrokeType(width * 3));
            g.setColour(c); g.strokePath(p, juce::PathStrokeType(width));
        };
        trace(proc.histIn, juce::Colour(0xff6c7fb8), 1.4f);
        trace(proc.histOut, col::cyan, 2.6f);
        g.restoreState();
    }
};

juce::AudioProcessorEditor* DefkaProcessor::createEditor() { return new DefkaEditor(*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new DefkaProcessor(); }
