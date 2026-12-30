#include <JuceHeader.h>
using namespace juce;

static String noteName (int n) { return MidiMessage::getMidiNoteName (n, true, true, 5); } // FL octaves

struct Sample { AudioBuffer<float> data; double rate; File file; };
using SamplePtr = std::shared_ptr<Sample>;
struct Voice { SamplePtr s; int note; double pos, age; float gain, fade, rPitch, rLen; bool releasing; };

class Processor : public AudioProcessor
{
public:
    AudioProcessorValueTreeState params { *this, nullptr, "STATE", layout() };
    MidiKeyboardState keys;

    Processor() : AudioProcessor (BusesProperties().withOutput ("Out", AudioChannelSet::stereo(), true))
    { formats.registerBasicFormats(); }

    static AudioProcessorValueTreeState::ParameterLayout layout()
    {
        AudioProcessorValueTreeState::ParameterLayout l;
        auto f = [&] (const char* id, const char* name, float lo, float hi, float step, float def)
        { l.add (std::make_unique<AudioParameterFloat> (ParameterID { id, 1 }, name, NormalisableRange<float> (lo, hi, step), def)); };
        f ("pitch", "Pitch", -24, 24, 1, 0);        f ("speed", "Speed", 0.25f, 4, 0.01f, 1);
        f ("length", "Length", 0.05f, 30, 0.01f, 30);
        f ("pmin", "Pitch min", -24, 24, 0.1f, -3); f ("pmax", "Pitch max", -24, 24, 0.1f, 3);
        f ("lmin", "Length min", 1, 100, 1, 50);    f ("lmax", "Length max", 1, 100, 1, 100);
        l.add (std::make_unique<AudioParameterBool> (ParameterID { "rand", 1 }, "Randomize", false));
        l.add (std::make_unique<AudioParameterBool> (ParameterID { "oneshot", 1 }, "One shot", true));
        return l;
    }
    float get (const char* id) const { return params.getRawParameterValue (id)->load(); }

    SamplePtr slot (int n) { const SpinLock::ScopedLockType sl (lock); return slots[n]; }
    void setSlot (int n, SamplePtr s)
    {
        const SpinLock::ScopedLockType sl (lock);
        if (slots[n]) retired.push_back (slots[n]); // never free memory on the audio thread
        slots[n] = s;
    }
    bool load (int n, const File& file)
    {
        std::unique_ptr<AudioFormatReader> r (formats.createReaderFor (file));
        if (r == nullptr || r->lengthInSamples < 2 || r->lengthInSamples > r->sampleRate * 600) return false;
        auto s = std::make_shared<Sample>();
        s->rate = r->sampleRate; s->file = file;
        s->data.setSize ((int) jmin (2u, r->numChannels), (int) r->lengthInSamples);
        r->read (&s->data, 0, (int) r->lengthInSamples, 0, true, true);
        setSlot (n, s);
        return true;
    }

    void prepareToPlay (double sr, int) override { hostRate = sr; voices.clear(); voices.reserve (64); keys.reset(); }
    void releaseResources() override {}

    void processBlock (AudioBuffer<float>& out, MidiBuffer& midi) override
    {
        ScopedNoDenormals nd;
        out.clear();
        keys.processNextMidiBuffer (midi, 0, out.getNumSamples(), true);
        int done = 0;
        for (const auto meta : midi)
        {
            render (out, done, meta.samplePosition);
            done = meta.samplePosition;
            auto m = meta.getMessage();
            if (m.isNoteOn()) start (m.getNoteNumber(), m.getFloatVelocity());
            else if (m.isNoteOff() && get ("oneshot") < 0.5f)
                { for (auto& v : voices) if (v.note == m.getNoteNumber()) v.releasing = true; }
            else if (m.isAllNotesOff() || m.isAllSoundOff())
                { for (auto& v : voices) v.releasing = true; }
        }
        render (out, done, out.getNumSamples());
    }

    void start (int note, float velocity)
    {
        auto s = slot (note);
        if (s == nullptr) return;
        float p = 0, len = 1;
        if (get ("rand") > 0.5f) // new values every note-on
        {
            p = jmap (random.nextFloat(), get ("pmin"), get ("pmax"));
            len = jmap (random.nextFloat(), get ("lmin"), get ("lmax")) / 100.0f;
        }
        if (voices.size() >= 64) voices.erase (voices.begin());
        voices.push_back ({ s, note, 0.0, 0.0, velocity, 1.0f, p, len, false });
    }

    void render (AudioBuffer<float>& out, int from, int to)
    {
        const float pitch = get ("pitch"), speed = get ("speed"), length = get ("length");
        const float fadeStep = (float) (1.0 / (0.005 * hostRate));
        for (auto& v : voices)
        {
            const auto& d = v.s->data;
            const double step = v.s->rate / hostRate * speed * std::pow (2.0, (pitch + v.rPitch) / 12.0);
            for (int i = from; i < to && v.fade > 0; ++i)
            {
                const int a = (int) v.pos;
                if (a >= d.getNumSamples() - 1) { v.fade = 0; break; }
                const float t = (float) (v.pos - a);
                for (int c = 0; c < out.getNumChannels(); ++c)
                {
                    const float* x = d.getReadPointer (jmin (c, d.getNumChannels() - 1));
                    out.addSample (c, i, (x[a] + t * (x[a + 1] - x[a])) * v.gain * v.fade);
                }
                v.pos += step;
                v.age += 1.0 / hostRate;
                if (v.releasing || v.age >= length * v.rLen) v.fade -= fadeStep;
            }
        }
        voices.erase (std::remove_if (voices.begin(), voices.end(), [] (const Voice& v) { return v.fade <= 0; }), voices.end());
    }

    void getStateInformation (MemoryBlock& dest) override
    {
        auto xml = params.copyState().createXml();
        auto* list = xml->createNewChildElement ("SAMPLES");
        for (int n = 0; n < 128; ++n)
            if (auto s = slot (n))
            {
                auto* e = list->createNewChildElement ("S");
                e->setAttribute ("note", n);
                e->setAttribute ("file", s->file.getFullPathName());
            }
        copyXmlToBinary (*xml, dest);
    }
    void setStateInformation (const void* data, int size) override
    {
        auto xml = getXmlFromBinary (data, size);
        if (xml == nullptr) return;
        for (int n = 0; n < 128; ++n) setSlot (n, nullptr);
        if (auto* list = xml->getChildByName ("SAMPLES"))
        {
            for (auto* e : list->getChildIterator())
                load (jlimit (0, 127, e->getIntAttribute ("note")), File (e->getStringAttribute ("file")));
            xml->removeChildElement (list, true);
        }
        params.replaceState (ValueTree::fromXml (*xml));
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Lunch Machine"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}

private:
    AudioFormatManager formats;
    SpinLock lock;
    SamplePtr slots[128];
    std::vector<SamplePtr> retired;
    std::vector<Voice> voices;
    Random random;
    double hostRate = 44100;
};

struct Keyboard : Component
{
    Processor& p; int selected = 60, held = -1;
    std::function<void (int)> onSelect;
    Keyboard (Processor& pr) : p (pr) {}
    static bool black (int n) { return MidiMessage::isMidiNoteBlack (n); }
    Rectangle<float> key (int n) const
    {
        int whites = 0;
        for (int i = 0; i < n; ++i) whites += black (i) ? 0 : 1;
        const float w = getWidth() / 75.0f;
        if (black (n)) return { whites * w - w * 0.35f, 0, w * 0.7f, getHeight() * 0.6f };
        return { whites * w, 0, w, (float) getHeight() };
    }
    int noteAt (Point<float> pt) const
    {
        for (bool b : { true, false })
            for (int n = 0; n < 128; ++n)
                if (black (n) == b && key (n).contains (pt)) return n;
        return -1;
    }
    void paint (Graphics& g) override
    {
        for (bool b : { false, true })
            for (int n = 0; n < 128; ++n)
            {
                if (black (n) != b) continue;
                auto r = key (n);
                g.setColour (n == selected ? Colour (0xff6fa8ff) : Colour (b ? 0xff2b3034 : 0xffd5dbdf));
                g.fillRect (r.reduced (0.5f, 0));
                if (p.slot (n)) { g.setColour (Colour (0xfff29b30)); g.fillRect (r.removeFromBottom (7).reduced (1.5f, 1)); }
                if (n % 12 == 0) { g.setColour (Colours::black); g.setFont (9.0f); g.drawText (noteName (n), key (n).withWidth (22).withTrimmedBottom (8), Justification::bottomLeft, false); }
            }
    }
    void mouseDown (const MouseEvent& e) override
    {
        held = noteAt (e.position);
        if (held < 0) return;
        onSelect (held);
        p.keys.noteOn (1, held, 0.8f);
    }
    void mouseUp (const MouseEvent&) override { if (held >= 0) p.keys.noteOff (1, held, 0); held = -1; }
};

struct Look : LookAndFeel_V4
{
    Look()
    {
        setColour (TextButton::buttonColourId, Colour (0xff4a5258));
        setColour (ListBox::backgroundColourId, Colour (0xff333a3f));
        setColour (ToggleButton::tickColourId, Colour (0xff7dff8a));
    }
    void drawRotarySlider (Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, Slider&) override
    {
        auto r = Rectangle<int> (x, y, w, h).toFloat().withSizeKeepingCentre (38, 38);
        g.setColour (Colour (0xff2b3034)); g.fillEllipse (r);
        const float a = a0 + pos * (a1 - a0);
        g.setColour (Colours::white);
        g.drawLine (Line<float> (r.getCentre().getPointOnCircumference (7, a), r.getCentre().getPointOnCircumference (17, a)), 2.0f);
    }
};

class Editor : public AudioProcessorEditor, public FileDragAndDropTarget, private ListBoxModel
{
public:
    Editor (Processor& pr) : AudioProcessorEditor (pr), p (pr), keyboard (pr)
    {
        setLookAndFeel (&look);
        const char* ids[] = { "pitch", "speed", "length", "pmin", "pmax", "lmin", "lmax" };
        for (int i = 0; i < 7; ++i)
        {
            auto& s = knobs[i];
            s.setSliderStyle (Slider::RotaryHorizontalVerticalDrag);
            s.setTextBoxStyle (Slider::TextBoxBelow, false, 64, 16);
            addAndMakeVisible (s);
            knobAtt.add (new AudioProcessorValueTreeState::SliderAttachment (p.params, ids[i], s));
        }
        for (auto* c : std::initializer_list<Component*> { &rand, &oneShot, &loadButton, &clearButton, &list, &keyboard })
            addAndMakeVisible (c);
        randAtt = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.params, "rand", rand);
        shotAtt = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.params, "oneshot", oneShot);
        list.setModel (this);
        list.setRowHeight (20);
        keyboard.onSelect = [this] (int n) { list.selectRow (n); };
        loadButton.onClick = [this] { browse(); };
        clearButton.onClick = [this] { p.setSlot (keyboard.selected, nullptr); refresh(); };
        setSize (760, 480);
        list.selectRow (60);
        list.scrollToEnsureRowIsOnscreen (66);
    }
    ~Editor() override { setLookAndFeel (nullptr); }

    void paint (Graphics& g) override
    {
        g.fillAll (Colour (0xff5f686e));
        g.setColour (Colour (0xff2b3034)); g.fillRect (0, 0, getWidth(), 28);
        g.setColour (Colours::white); g.setFont (15.0f);
        g.drawText ("Lunch Machine", 10, 0, 200, 28, Justification::centredLeft);
        g.setFont (11.0f);
        const char* names[] = { "PITCH", "SPEED", "LENGTH (s)", "PITCH MIN", "PITCH MAX", "LEN MIN %", "LEN MAX %" };
        for (int i = 0; i < 7; ++i)
            g.drawText (names[i], knobs[i].getX(), 32, knobs[i].getWidth(), 14, Justification::centred);
    }
    void resized() override
    {
        for (int i = 0; i < 7; ++i) knobs[i].setBounds (i < 3 ? 10 + i * 80 : 376 + (i - 3) * 94, 46, 76, 62);
        rand.setBounds (254, 52, 112, 22);
        oneShot.setBounds (254, 80, 112, 22);
        loadButton.setBounds (10, 116, 100, 24);
        clearButton.setBounds (116, 116, 70, 24);
        list.setBounds (10, 146, 740, 240);
        keyboard.setBounds (5, 394, 750, 80);
    }

    bool isInterestedInFileDrag (const StringArray& f) override { return File (f[0]).hasFileExtension ("wav;mp3"); }
    void filesDropped (const StringArray& files, int x, int y) override
    {
        int n = -1;
        if (keyboard.getBounds().contains (x, y)) n = keyboard.noteAt ((Point<int> (x, y) - keyboard.getPosition()).toFloat());
        else if (list.getBounds().contains (x, y)) n = list.getRowContainingPosition (x - list.getX(), y - list.getY());
        if (n < 0) return;
        const int first = n;
        for (auto& f : files) // several files fill the following keys
            if (n < 128 && File (f).hasFileExtension ("wav;mp3") && p.load (n, File (f))) ++n;
        list.selectRow (first);
        refresh();
    }

private:
    int getNumRows() override { return 128; }
    void paintListBoxItem (int n, Graphics& g, int w, int h, bool sel) override
    {
        if (sel) g.fillAll (Colour (0xff4d6d8f));
        auto s = p.slot (n);
        g.setColour (s ? Colours::white : Colours::grey); g.setFont (13.0f);
        g.drawText (noteName (n), 8, 0, 50, h, Justification::centredLeft);
        g.drawText (s ? s->file.getFileName() : String ("drop wav / mp3 here"), 64, 0, w - 70, h, Justification::centredLeft);
    }
    void selectedRowsChanged (int row) override { if (row >= 0) { keyboard.selected = row; keyboard.repaint(); } }
    void listBoxItemDoubleClicked (int, const MouseEvent&) override { browse(); }
    void refresh() { list.repaint(); keyboard.repaint(); }
    void browse()
    {
        const int n = keyboard.selected;
        chooser = std::make_unique<FileChooser> ("Sample for " + noteName (n), File(), "*.wav;*.mp3");
        chooser->launchAsync (FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles,
                              [this, n] (const FileChooser& c) { if (c.getResult().existsAsFile()) p.load (n, c.getResult()); refresh(); });
    }

    Processor& p;
    Look look;
    Keyboard keyboard;
    ListBox list;
    Slider knobs[7];
    ToggleButton rand { "Randomize" }, oneShot { "One shot" };
    TextButton loadButton { "Load sample" }, clearButton { "Clear" };
    OwnedArray<AudioProcessorValueTreeState::SliderAttachment> knobAtt;
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> randAtt, shotAtt;
    std::unique_ptr<FileChooser> chooser;
};

AudioProcessorEditor* Processor::createEditor() { return new Editor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor(); }
