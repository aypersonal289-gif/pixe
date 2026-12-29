#include <juce_audio_utils/juce_audio_utils.h>
#include "Engine.h"

static const char* fxNames[] { "Throw", "Reverse", "Stutter", "Tape", "Demon", "Doubler" };
static const juce::uint32 fxColours[] { 0xffd9622b, 0xff13877b, 0xff5b7c23, 0xff9a4d76, 0xff33468c, 0xff6f6a60 };
static const double divisions[] { 1.0, 0.5, 0.25, 0.125 };
static const double throwTimes[] { 1.0, 0.75, 0.5, 0.25 };
constexpr int peaksPerBeat = 16, numPeaks = 4096;

class Processor : public juce::AudioProcessor
{
public:
    Processor() : AudioProcessor (BusesProperties().withInput ("In", juce::AudioChannelSet::stereo(), true)
                                                   .withOutput ("Out", juce::AudioChannelSet::stereo(), true)),
                  params (*this, nullptr, "P", layout())
    {
        for (auto& p : peaks) p = 0;
    }

    static juce::AudioProcessorValueTreeState::ParameterLayout layout()
    {
        juce::AudioProcessorValueTreeState::ParameterLayout l;
        for (int i = 0; i < NumFx; ++i)
        {
            const juce::String n (fxNames[i]);
            l.add (std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { n + "Mix", 1 }, n + " Mix", 0.0f, 1.0f, 1.0f));
            l.add (std::make_unique<juce::AudioParameterBool> (juce::ParameterID { n + "On", 1 }, n + " On", true));
        }
        l.add (std::make_unique<juce::AudioParameterChoice> (juce::ParameterID { "div", 1 }, "Stutter", juce::StringArray { "1/4", "1/8", "1/16", "1/32" }, 1));
        l.add (std::make_unique<juce::AudioParameterChoice> (juce::ParameterID { "throw", 1 }, "Throw Time", juce::StringArray { "1/4", "1/8.", "1/8", "1/16" }, 1));
        l.add (std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { "fb", 1 }, "Feedback", 0.0f, 0.85f, 0.45f));
        l.add (std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { "out", 1 }, "Output dB", -24.0f, 12.0f, 0.0f));
        return l;
    }

    Settings settings()
    {
        Settings s;
        for (int i = 0; i < NumFx; ++i)
        {
            s.mix[i] = *params.getRawParameterValue (juce::String (fxNames[i]) + "Mix");
            s.on[i] = *params.getRawParameterValue (juce::String (fxNames[i]) + "On") > 0.5f;
        }
        s.stutterBeats = divisions[(int) *params.getRawParameterValue ("div")];
        s.throwBeats = throwTimes[(int) *params.getRawParameterValue ("throw")];
        s.feedback = *params.getRawParameterValue ("fb");
        return s;
    }

    void prepareToPlay (double sr, int) override
    {
        const juce::SpinLock::ScopedLockType sl (captureLock);
        if (! juce::approximatelyEqual (sr, rate) || capture.getNumSamples() == 0)
        {
            rate = sr;
            capture.setSize (2, (int) (sr * 180.0));   // toma de hasta 3 minutos
            capture.clear();
        }
        engine.prepare (sr);
        outGain.reset (sr, 0.02);
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& b) const override
    {
        const auto o = b.getMainOutputChannelSet();
        return o == b.getMainInputChannelSet() && (o == juce::AudioChannelSet::mono() || o == juce::AudioChannelSet::stereo());
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        bool playing = true, hostTime = false;
        double beat = freeBeat, tempo = bpm;
        if (auto* head = getPlayHead())
            if (auto pos = head->getPosition())
            {
                if (auto t = pos->getBpm()) tempo = *t;
                if (auto q = pos->getPpqPosition()) { beat = *q; hostTime = true; }
                playing = pos->getIsPlaying();
            }
        bpm = tempo;
        {
            const juce::SpinLock::ScopedTryLockType tl (regionLock);
            if (tl.isLocked()) audioRegions = shared;
        }
        const auto s = settings();
        outGain.setTargetValue (juce::Decibels::decibelsToGain (params.getRawParameterValue ("out")->load()));
        const double spb = rate * 60.0 / juce::jmax (20.0, tempo);
        const juce::SpinLock::ScopedTryLockType cl (captureLock);
        auto* left = buffer.getWritePointer (0);
        auto* right = buffer.getNumChannels() > 1 ? buffer.getWritePointer (1) : nullptr;

        for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            const double b = beat + (playing ? i / spb : 0.0);
            float l = left[i], r = right != nullptr ? right[i] : l;
            if (playing && b >= 0)
            {
                const auto idx = (juce::int64) (b * spb);
                if (cl.isLocked() && idx < capture.getNumSamples())
                {
                    capture.setSample (0, (int) idx, l);
                    capture.setSample (1, (int) idx, r);
                }
                const int p = (int) (b * peaksPerBeat);
                if (p < numPeaks)
                {
                    if (p != lastPeak) { peaks[(size_t) p] = 0; lastPeak = p; }
                    peaks[(size_t) p] = juce::jmax (peaks[(size_t) p].load(), std::abs (l), std::abs (r));
                }
            }
            engine.process (l, r, playing ? b : -1.0, tempo, audioRegions, s);
            const float g = outGain.getNextValue();
            left[i] = l * g;
            if (right != nullptr) right[i] = r * g;
        }
        playBeat = beat;
        if (! hostTime) freeBeat += buffer.getNumSamples() / spb;
    }

    // --- edición (hilo de mensajes) ---
    std::vector<Region> regions;
    void publish()
    {
        const juce::SpinLock::ScopedLockType sl (regionLock);
        shared.n = (int) juce::jmin ((size_t) maxRegions, regions.size());
        std::copy_n (regions.begin(), shared.n, shared.r.begin());
    }
    void checkpoint() { undoStack.push_back (regions); if (undoStack.size() > 100) undoStack.erase (undoStack.begin()); redoStack.clear(); }
    void undo() { swapHistory (undoStack, redoStack); }
    void redo() { swapHistory (redoStack, undoStack); }

    juce::File render()   // procesa la toma capturada y la escribe en WAV
    {
        double end = 0;
        for (auto& g : regions) end = juce::jmax (end, g.end);
        for (int p = 0; p < numPeaks; ++p) if (peaks[(size_t) p] > 0.001f) end = juce::jmax (end, (p + 1.0) / peaksPerBeat);
        const double spb = rate * 60.0 / bpm;
        const int n = (int) juce::jmin (end * spb, (double) capture.getNumSamples());
        if (n <= 0) return {};
        juce::AudioBuffer<float> out (2, n);
        {
            const juce::SpinLock::ScopedLockType sl (captureLock);
            for (int c = 0; c < 2; ++c) out.copyFrom (c, 0, capture, c, 0, n);
        }
        Engine offline; offline.prepare (rate);
        RegionList list = shared; const auto s = settings();
        const float g = juce::Decibels::decibelsToGain (params.getRawParameterValue ("out")->load());
        for (int i = 0; i < n; ++i)
        {
            float l = out.getSample (0, i), r = out.getSample (1, i);
            offline.process (l, r, i / spb, bpm, list, s);
            out.setSample (0, i, l * g); out.setSample (1, i, r * g);
        }
        auto file = juce::File::getSpecialLocation (juce::File::userMusicDirectory)
                        .getChildFile ("MUSICDRAW").getChildFile ("render_" + juce::String (juce::Time::currentTimeMillis()) + ".wav");
        file.getParentDirectory().createDirectory();
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::FileOutputStream> stream (file.createOutputStream());
        if (stream == nullptr) return {};
        std::unique_ptr<juce::AudioFormatWriter> writer (wav.createWriterFor (stream.get(), rate, 2, 24, {}, 0));
        if (writer == nullptr) return {};
        stream.release();
        writer->writeFromAudioSampleBuffer (out, 0, n);
        return file;
    }

    // --- estado y presets ---
    juce::ValueTree state()
    {
        auto v = params.copyState();
        v.removeChild (v.getChildWithName ("REGIONS"), nullptr);
        juce::ValueTree list ("REGIONS");
        for (auto& g : regions)
            list.appendChild (juce::ValueTree ("R", { { "s", g.start }, { "e", g.end }, { "f", g.fx }, { "h", g.shape } }), nullptr);
        v.appendChild (list, nullptr);
        return v;
    }
    void restore (const juce::ValueTree& v)
    {
        if (! v.hasType ("P")) return;
        params.replaceState (v.createCopy());
        regions.clear();
        for (auto c : v.getChildWithName ("REGIONS"))
            regions.push_back ({ c["s"], c["e"], juce::jlimit (0, NumFx - 1, (int) c["f"]), juce::jlimit (0, NumShapes - 1, (int) c["h"]) });
        publish();
    }
    void getStateInformation (juce::MemoryBlock& m) override { if (auto x = state().createXml()) copyXmlToBinary (*x, m); }
    void setStateInformation (const void* d, int n) override { if (auto x = getXmlFromBinary (d, n)) restore (juce::ValueTree::fromXml (*x)); }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "MUSICDRAW"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 5.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    juce::AudioProcessorValueTreeState params;
    std::array<std::atomic<float>, numPeaks> peaks;
    std::atomic<double> playBeat { 0 }, bpm { 120 };

private:
    void swapHistory (std::vector<std::vector<Region>>& from, std::vector<std::vector<Region>>& to)
    {
        if (from.empty()) return;
        to.push_back (regions); regions = from.back(); from.pop_back(); publish();
    }
    std::vector<std::vector<Region>> undoStack, redoStack;
    juce::SpinLock regionLock, captureLock;
    RegionList shared, audioRegions;
    juce::AudioBuffer<float> capture;
    Engine engine;
    juce::SmoothedValue<float> outGain;
    double rate = 0, freeBeat = 0;
    int lastPeak = -1;
};

// --- Interfaz propia: cuaderno claro, un carril por efecto ---
class Timeline : public juce::Component
{
public:
    enum Tool { Draw, Erase, Cut, Move };
    Timeline (Processor& proc) : p (proc) {}
    int tool = Draw, shape = Flat;
    bool snap = true;
    double first = 0, visible = 16;

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xfffffdf7));
        const float waveH = getHeight() * 0.42f, lane = (getHeight() - waveH) / NumFx;
        for (int b = (int) first; b <= first + visible; ++b)
        {
            g.setColour (juce::Colour (b % 4 == 0 ? 0xffb9b2a3 : 0xffe6e0d2));
            g.drawVerticalLine ((int) x (b), 0.0f, (float) getHeight());
            if (b % 4 == 0) { g.setColour (juce::Colour (0xff4a463e)); g.drawText (juce::String (b / 4 + 1), (int) x (b) + 4, 2, 40, 14, juce::Justification::left); }
        }
        g.setColour (juce::Colour (0xff24221e));
        for (int px = 0; px < getWidth(); ++px)
        {
            const int a = (int) (beatAt ((float) px) * peaksPerBeat), z = (int) (beatAt ((float) px + 1) * peaksPerBeat);
            float v = 0;
            for (int i = juce::jmax (0, a); i <= juce::jmin (numPeaks - 1, z); ++i) v = juce::jmax (v, p.peaks[(size_t) i].load());
            const float h = juce::jmin (1.0f, v) * waveH * 0.45f;
            if (h > 0) g.drawVerticalLine (px, waveH / 2 - h, waveH / 2 + h);
        }
        for (int f = 0; f < NumFx; ++f)
        {
            g.setColour (juce::Colour (0xff6f6a60));
            g.drawHorizontalLine ((int) (waveH + f * lane), 0.0f, (float) getWidth());
            g.drawText (fxNames[f], 6, (int) (waveH + f * lane), 70, (int) lane, juce::Justification::centredLeft);
        }
        for (auto& r : p.regions)
        {
            juce::Rectangle<float> box (x (r.start), waveH + r.fx * lane + 3, x (r.end) - x (r.start), lane - 6);
            juce::Path path;
            path.addQuadrilateral (box.getX(), r.shape == FadeIn ? box.getBottom() - 4 : box.getY(),
                                   box.getRight(), r.shape == FadeOut ? box.getBottom() - 4 : box.getY(),
                                   box.getRight(), box.getBottom(), box.getX(), box.getBottom());
            g.setColour (juce::Colour (fxColours[r.fx]).withAlpha (0.85f));
            g.fillPath (path);
        }
        g.setColour (juce::Colours::red);
        g.drawVerticalLine ((int) x (p.playBeat.load()), 0.0f, (float) getHeight());
    }

    void mouseDown (const juce::MouseEvent& e) override
    {
        drag = -1;
        const float waveH = getHeight() * 0.42f, lane = (getHeight() - waveH) / NumFx;
        if (e.position.y < waveH) return;
        const int f = juce::jlimit (0, NumFx - 1, (int) ((e.position.y - waveH) / lane));
        const double b = beatAt (e.position.x);
        int hit = -1;
        for (int i = 0; i < (int) p.regions.size(); ++i)
            if (p.regions[(size_t) i].fx == f && b >= p.regions[(size_t) i].start && b < p.regions[(size_t) i].end) hit = i;

        if (tool == Draw && hit < 0 && (int) p.regions.size() < maxRegions)
        {
            p.checkpoint();
            const double s = snap ? std::floor (b * 4) / 4 : b;
            p.regions.push_back ({ s, s + 0.25, f, shape });
            drag = (int) p.regions.size() - 1; resize = true;
        }
        else if (hit >= 0)
        {
            p.checkpoint();
            auto r = p.regions[(size_t) hit];
            if (tool == Erase) p.regions.erase (p.regions.begin() + hit);
            else if (tool == Cut)
            {
                const double c = quant (b);
                if (c > r.start && c < r.end && (int) p.regions.size() < maxRegions)
                {
                    p.regions[(size_t) hit].end = c; r.start = c; p.regions.push_back (r);
                }
            }
            else { drag = hit; resize = x (r.end) - e.position.x < 8; offset = b - r.start; }
        }
        p.publish(); repaint();
    }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (drag < 0 || drag >= (int) p.regions.size()) return;
        auto& r = p.regions[(size_t) drag];
        const double b = beatAt (e.position.x);
        if (resize) r.end = juce::jmax (r.start + 0.125, quant (b));
        else { const double len = r.end - r.start; r.start = juce::jmax (0.0, quant (b - offset)); r.end = r.start + len; }
        p.publish(); repaint();
    }
    void mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override
    {
        if (e.mods.isCtrlDown()) visible = juce::jlimit (4.0, 128.0, visible * (w.deltaY > 0 ? 0.8 : 1.25));
        else first = juce::jlimit (0.0, 256.0 - visible, first - w.deltaY * visible * 0.5);
        repaint();
    }

private:
    float x (double beat) const { return (float) ((beat - first) / visible * getWidth()); }
    double beatAt (float px) const { return juce::jmax (0.0, first + px / juce::jmax (1, getWidth()) * visible); }
    double quant (double b) const { return snap ? std::round (b * 4) / 4 : b; }
    Processor& p;
    int drag = -1;
    bool resize = false;
    double offset = 0;
};

class Editor : public juce::AudioProcessorEditor, public juce::DragAndDropContainer, private juce::Timer
{
    using SA = juce::AudioProcessorValueTreeState::SliderAttachment;
    using BA = juce::AudioProcessorValueTreeState::ButtonAttachment;
    using CA = juce::AudioProcessorValueTreeState::ComboBoxAttachment;

    struct DragOut : juce::TextButton
    {
        std::function<juce::File()> make;
        bool busy = false;
        void mouseDrag (const juce::MouseEvent& e) override
        {
            if (busy || e.getDistanceFromDragStart() < 8) return;
            busy = true;
            auto f = make();
            if (f.existsAsFile()) juce::DragAndDropContainer::performExternalDragDropOfFiles ({ f.getFullPathName() }, false, this);
            busy = false;
        }
    };

public:
    Editor (Processor& proc) : AudioProcessorEditor (proc), p (proc), timeline (proc)
    {
        look.setColourScheme (juce::LookAndFeel_V4::getLightColourScheme());
        setLookAndFeel (&look);
        addAndMakeVisible (timeline);
        const char* names[] { "Dibujar", "Borrar", "Cortar", "Mover", "Deshacer", "Rehacer", "Limpiar", "Imán", "Guardar", "Cargar" };
        for (int i = 0; i < 10; ++i)
        {
            auto& b = buttons[i];
            b.setButtonText (juce::String::fromUTF8 (names[i]));
            addAndMakeVisible (b);
            if (i < 4) { b.setRadioGroupId (1); b.setClickingTogglesState (true); b.onClick = [this, i] { timeline.tool = i; }; }
        }
        buttons[0].setToggleState (true, juce::dontSendNotification);
        buttons[4].onClick = [this] { p.undo(); };
        buttons[5].onClick = [this] { p.redo(); };
        buttons[6].onClick = [this] { p.checkpoint(); p.regions.clear(); p.publish(); };
        buttons[7].setClickingTogglesState (true);
        buttons[7].setToggleState (true, juce::dontSendNotification);
        buttons[7].onClick = [this] { timeline.snap = buttons[7].getToggleState(); };
        buttons[8].onClick = [this] { choose (true); };
        buttons[9].onClick = [this] { choose (false); };

        shapeBox.addItemList ({ "Plano", "Entrada", "Salida" }, 1);
        shapeBox.setSelectedId (1);
        shapeBox.onChange = [this] { timeline.shape = shapeBox.getSelectedId() - 1; };
        divBox.addItemList ({ "Stutter 1/4", "Stutter 1/8", "Stutter 1/16", "Stutter 1/32" }, 1);
        throwBox.addItemList ({ "Throw 1/4", "Throw 1/8.", "Throw 1/8", "Throw 1/16" }, 1);
        divA = std::make_unique<CA> (p.params, "div", divBox);
        throwA = std::make_unique<CA> (p.params, "throw", throwBox);
        for (juce::Component* c : { (juce::Component*) &shapeBox, (juce::Component*) &divBox, (juce::Component*) &throwBox, (juce::Component*) &toDaw })
            addAndMakeVisible (c);
        toDaw.setButtonText ("Arrastrar al DAW");
        toDaw.make = [this] { return p.render(); };

        const juce::String ids[] { "ThrowMix", "ReverseMix", "StutterMix", "TapeMix", "DemonMix", "DoublerMix", "fb", "out" };
        const char* labels[] { "Throw", "Reverse", "Stutter", "Tape", "Demon", "Doubler", "Feedback", "Salida dB" };
        for (int i = 0; i < 8; ++i)
        {
            sliders[i].setSliderStyle (juce::Slider::LinearHorizontal);
            sliders[i].setTextBoxStyle (juce::Slider::TextBoxRight, false, 48, 20);
            addAndMakeVisible (sliders[i]);
            sliderA[i] = std::make_unique<SA> (p.params, ids[i], sliders[i]);
            if (i < NumFx)
            {
                on[i].setButtonText (labels[i]);
                on[i].setColour (juce::ToggleButton::textColourId, juce::Colour (fxColours[i]));
                onA[i] = std::make_unique<BA> (p.params, juce::String (fxNames[i]) + "On", on[i]);
            }
            else on[i].setButtonText (labels[i]);
            addAndMakeVisible (on[i]);
        }
        setResizable (true, true);
        setResizeLimits (900, 560, 1800, 1100);
        setSize (1000, 620);
        startTimerHz (30);
    }
    ~Editor() override { setLookAndFeel (nullptr); }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xffece6d8));
        g.setColour (juce::Colour (0xff24221e));
        g.setFont (juce::Font (juce::FontOptions (24.0f, juce::Font::bold)));
        g.drawText ("MUSICDRAW", 14, 8, 200, 34, juce::Justification::centredLeft);
        g.setFont (juce::Font (juce::FontOptions (14.0f)));
        g.drawText (juce::String (p.bpm.load(), 1) + " BPM  |  Ctrl + rueda: zoom", getWidth() - 320, 8, 306, 34, juce::Justification::centredRight);
    }
    void resized() override
    {
        auto a = getLocalBounds().reduced (10);
        a.removeFromTop (38);
        auto bar = a.removeFromTop (30);
        const int w = bar.getWidth() / 10;
        for (auto& b : buttons) b.setBounds (bar.removeFromLeft (w).reduced (2));
        auto bottom = a.removeFromBottom (150);
        auto row = bottom.removeFromTop (30);
        for (juce::Component* c : { (juce::Component*) &shapeBox, (juce::Component*) &divBox, (juce::Component*) &throwBox, (juce::Component*) &toDaw })
            c->setBounds (row.removeFromLeft (getWidth() / 4 - 5).reduced (3));
        const int half = bottom.getWidth() / 2;
        for (int i = 0; i < 8; ++i)
        {
            juce::Rectangle<int> cell (bottom.getX() + (i / 4) * half, bottom.getY() + (i % 4) * 30, half, 30);
            on[i].setBounds (cell.removeFromLeft (110));
            sliders[i].setBounds (cell.reduced (4));
        }
        on[6].setEnabled (false); on[7].setEnabled (false);
        timeline.setBounds (a.reduced (0, 6));
    }

private:
    void timerCallback() override { timeline.repaint(); repaint (0, 0, getWidth(), 46); }
    void choose (bool save)
    {
        chooser = std::make_unique<juce::FileChooser> (save ? "Guardar preset" : "Cargar preset",
                      juce::File::getSpecialLocation (juce::File::userDocumentsDirectory), "*.mdraw");
        const int flags = (save ? juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting
                                : juce::FileBrowserComponent::openMode) | juce::FileBrowserComponent::canSelectFiles;
        chooser->launchAsync (flags, [this, save] (const juce::FileChooser& fc)
        {
            auto f = fc.getResult();
            if (f == juce::File()) return;
            if (save) { if (auto x = p.state().createXml()) x->writeTo (f.withFileExtension ("mdraw")); }
            else if (auto x = juce::parseXML (f)) { p.checkpoint(); p.restore (juce::ValueTree::fromXml (*x)); }
        });
    }
    Processor& p;
    juce::LookAndFeel_V4 look;
    Timeline timeline;
    juce::TextButton buttons[10];
    juce::ComboBox shapeBox, divBox, throwBox;
    DragOut toDaw;
    juce::Slider sliders[8];
    juce::ToggleButton on[8];
    std::unique_ptr<SA> sliderA[8];
    std::unique_ptr<BA> onA[NumFx];
    std::unique_ptr<CA> divA, throwA;
    std::unique_ptr<juce::FileChooser> chooser;
};

juce::AudioProcessorEditor* Processor::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor(); }
