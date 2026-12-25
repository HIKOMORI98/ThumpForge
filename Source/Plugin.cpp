#include <juce_audio_utils/juce_audio_utils.h>
using namespace juce;

struct Spec { const char* id; const char* name; float lo, hi, def; };
static const Spec specs[] = {
  {"pvol","Punch level",0,1,0.9f}, {"psweep","Punch sweep",50,600,280}, {"ptime","Sweep ms",5,80,25},
  {"plen","Punch ms",60,300,160}, {"click","Click",0,1,0.3f},
  {"tvol","Tail level",0,1,0.8f}, {"rise","Tail rise",0.3f,5,2}, {"tone","Tail tone",0,1,0.4f},
  {"drive","Drive",1,30,8}, {"clip","Clip",1,4,1.5f}, {"fold","Fold",0,1,0},
  {"slvl","Snare level",0,1,0.9f}, {"stune","Tune Hz",150,400,230}, {"sring","Pan ring",0,1,0.6f},
  {"snoise","Noise",0,1,0.5f}, {"sdrive","Snare drive",1,12,4} };
constexpr int N = 16, K = 11;   // the first K knobs belong to the kick
constexpr double snareLen = 0.45;
struct Sample { AudioBuffer<float> data; double rate; String path; };
struct Kick { float v[N]; double f0, len; const Sample* smp[4]; };
static float read (const Sample& s, double t)
{
  double x = t * s.rate; int i = (int) x;
  if (i + 1 >= s.data.getNumSamples()) return 0;
  auto* d = s.data.getReadPointer (0);
  return d[i] + (float) (x - i) * (d[i + 1] - d[i]);
}

// Pure function of time, so audio, display and export always match
static float kickAt (const Kick& k, double t)
{
  if (t < 0 || t >= k.len) return 0;
  const double tau = k.v[2] * 0.001, pl = k.v[3] * 0.001, w = MathConstants<double>::twoPi;
  double ph = k.f0 * t + k.v[1] * tau * (1 - std::exp (-t / tau));
  double pEnv = t < pl ? 1 - std::pow (t / pl, 3.0) : 0;
  double out = (k.smp[0] ? read (*k.smp[0], t) : std::tanh (2.0 * std::sin (w * ph)) * pEnv) * k.v[0];

  auto n = (uint32) (t * 48000);
  n = (n ^ 61u) * 2654435761u; n ^= n >> 15;
  out += (k.smp[1] ? read (*k.smp[1], t) : (n / 2147483648.0 - 1.0) * std::exp (-t / 0.002)) * k.v[4];
  if (k.smp[2]) out += read (*k.smp[2], t) * k.v[5];

  const double start = pl * 0.75;
  if (! k.smp[2] && t > start)
  {
    double x = (t - start) / (k.len - start), p = w * k.f0 * t;
    double s = std::sin (p) + k.v[7] * (0.6 * std::sin (2 * p) + 0.4 * std::sin (3 * p) + 0.3 * std::sin (5 * p));
    out += std::tanh (s * k.v[8]) * std::pow (x, (double) k.v[6]) * k.v[5];
  }
  if (k.v[10] > 0)
    out += k.v[10] * (std::sin (out * (1 + 6 * k.v[10]) * MathConstants<double>::halfPi) - out);
  double fade = jmin (1.0, t / 0.0005, (k.len - t) / 0.005);
  return (float) (jlimit (-1.0, 1.0, out * k.v[9]) * fade * 0.95);
}

static double snareDur (const Kick& k)
{
  return k.smp[3] ? k.smp[3]->data.getNumSamples() / k.smp[3]->rate : snareLen;
}
static float snareAt (const Kick& k, double t)
{
  if (t < 0 || t >= snareDur (k)) return 0;
  if (k.smp[3]) return read (*k.smp[3], t) * k.v[11];
  const double w = MathConstants<double>::twoPi, f = k.v[12];
  double body = std::sin (w * (f * t + f * 0.6 * 0.012 * (1 - std::exp (-t / 0.012)))) * std::exp (-t / 0.07);

  // Inharmonic partials give the struck-metal "pan" tone
  double ring = (std::sin (w * f * 2.32 * t) + 0.7 * std::sin (w * f * 3.87 * t) + 0.5 * std::sin (w * f * 5.41 * t))
                * std::exp (-t / (0.03 + 0.12 * k.v[13])) * k.v[13];

  auto n = (uint32) (t * 48000);
  n = (n ^ 61u) * 2654435761u; n ^= n >> 15;
  double noise = (n / 2147483648.0 - 1.0) * std::exp (-t / 0.09) * k.v[14];

  double fade = jmin (1.0, t / 0.0005, (snareLen - t) / 0.02);
  return (float) (std::tanh ((body + 0.6 * ring + noise) * k.v[15]) * k.v[11] * fade * 0.95);
}

struct Processor : AudioProcessor
{
  std::atomic<bool> snareTab { false };
  double spos = -1;
  AudioProcessorValueTreeState state;
  std::atomic<double> bpm { 150 };
  std::atomic<int> note { 32 };   // G#1, about 52 Hz
  std::atomic<bool> preview { false };
  double rate = 44100, pos = -1;

  // Loaded samples stay alive until the plugin closes, so the audio thread never reads freed memory
  OwnedArray<Sample> pool;
  std::atomic<Sample*> slot[4] {};

  void step (int i, int dir)   // previous / next file in the same folder
  {
    auto* s = slot[i].load();
    if (s == nullptr) return;
    const File now (s->path);
    auto files = now.getParentDirectory().findChildFiles (File::findFiles, false, "*.wav;*.aif;*.aiff;*.flac");
    files.sort();
    if (! files.isEmpty()) load (i, files[(files.indexOf (now) + dir + files.size()) % files.size()]);
  }

  void load (int i, const File& f)
  {
    for (auto* old : pool) if (old->path == f.getFullPathName()) { slot[i] = old; return; }
    AudioFormatManager fm; fm.registerBasicFormats();
    std::unique_ptr<AudioFormatReader> rd (fm.createReaderFor (f));
    if (rd == nullptr) return;
    auto* s = pool.add (new Sample());
    const int len = (int) jmin (rd->lengthInSamples, (int64) (rd->sampleRate * 5));
    s->data.setSize (1, len); s->rate = rd->sampleRate; s->path = f.getFullPathName();
    rd->read (&s->data, 0, len, 0, true, false);
    slot[i] = s;
  }
  static AudioProcessorValueTreeState::ParameterLayout layout()
  {
    AudioProcessorValueTreeState::ParameterLayout l;
    for (auto& s : specs)
      l.add (std::make_unique<AudioParameterFloat> (ParameterID { s.id, 1 }, s.name, NormalisableRange<float> (s.lo, s.hi), s.def));
    return l;
  }
  Processor() : AudioProcessor (BusesProperties().withOutput ("Out", AudioChannelSet::stereo(), true)),
                state (*this, nullptr, "P", layout()) {}

  Kick kick()
  {
    Kick k;
    for (int i = 0; i < 4; ++i) k.smp[i] = slot[i].load();
    for (int i = 0; i < N; ++i) k.v[i] = state.getRawParameterValue (specs[i].id)->load();
    k.f0 = 440.0 * std::pow (2.0, (note.load() - 69) / 12.0);
    k.len = 60.0 / bpm.load();
    return k;
  }
  void prepareToPlay (double r, int) override { rate = r; pos = spos = -1; }
  void releaseResources() override {}
  void processBlock (AudioBuffer<float>& buf, MidiBuffer& midi) override
  {
    ScopedNoDenormals nd;
    buf.clear();
    if (auto* ph = getPlayHead())
      if (auto p = ph->getPosition())
        if (auto b = p->getBpm()) if (*b > 0) bpm = *b;
    if (preview.exchange (false)) (snareTab ? spos : pos) = 0;
    auto k = kick();
    auto it = midi.begin();
    for (int i = 0; i < buf.getNumSamples(); ++i)
    {
      for (; it != midi.end() && (*it).samplePosition <= i; ++it)
      {
        auto m = (*it).getMessage();
        if (m.isNoteOn())
        {
          if (m.getNoteNumber() >= 72) spos = 0;
          else { note = m.getNoteNumber(); k = kick(); pos = 0; }
        }
      }
      float s = 0;
      if (pos >= 0) { s += kickAt (k, pos / rate); if (++pos / rate >= k.len) pos = -1; }
      if (spos >= 0) { s += snareAt (k, spos / rate); if (++spos / rate >= snareDur (k)) spos = -1; }
      s = jlimit (-1.0f, 1.0f, s);
      for (int c = 0; c < buf.getNumChannels(); ++c) buf.setSample (c, i, s);
    }
  }
  AudioProcessorEditor* createEditor() override;
  bool hasEditor() const override { return true; }
  const String getName() const override { return "Thump Forge"; }
  bool acceptsMidi() const override { return true; }
  bool producesMidi() const override { return false; }
  double getTailLengthSeconds() const override { return 1.0; }
  int getNumPrograms() override { return 1; }
  int getCurrentProgram() override { return 0; }
  void setCurrentProgram (int) override {}
  const String getProgramName (int) override { return {}; }
  void changeProgramName (int, const String&) override {}
  void getStateInformation (MemoryBlock& d) override
  {
    auto t = state.copyState(); t.setProperty ("note", note.load(), nullptr);
    for (int i = 0; i < 4; ++i)
    {
      auto* s = slot[i].load();
      t.setProperty ("file" + String (i), s ? s->path : String(), nullptr);
    }
    if (auto x = t.createXml()) copyXmlToBinary (*x, d);
  }
  void setStateInformation (const void* d, int size) override
  {
    if (auto x = getXmlFromBinary (d, size))
    {
      auto t = ValueTree::fromXml (*x);
      note = (int) t.getProperty ("note", 32);
      for (int i = 0; i < 4; ++i)
      {
        auto path = t.getProperty ("file" + String (i)).toString();
        slot[i] = nullptr;
        if (path.isNotEmpty()) load (i, File (path));
      }
      state.replaceState (t);
    }
  }
};

struct DragButton : TextButton
{
  std::function<void()> onDragOut;
  void mouseDrag (const MouseEvent& e) override { if (e.getDistanceFromDragStart() > 6 && onDragOut) onDragOut(); }
};

struct Look : LookAndFeel_V4
{
  Look()
  {
    setColour (TextButton::buttonColourId, Colour (0xff342946));
    setColour (Slider::textBoxOutlineColourId, Colours::transparentBlack);
    setColour (Label::textColourId, Colour (0xffd6cce6));
  }
  void drawRotarySlider (Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, Slider& s) override
  {
    auto box = Rectangle<int> (x, y, w, h).toFloat().reduced (7);
    const float rad = jmin (box.getWidth(), box.getHeight()) / 2, a = a0 + pos * (a1 - a0);
    auto c = box.getCentre();
    PathStrokeType stroke (4.0f, PathStrokeType::curved, PathStrokeType::rounded);
    Path back, value;
    back.addCentredArc (c.x, c.y, rad, rad, 0, a0, a1, true);
    value.addCentredArc (c.x, c.y, rad, rad, 0, a0, a, true);
    g.setColour (Colour (0xff47395f)); g.strokePath (back, stroke);
    g.setColour (s.findColour (Slider::rotarySliderFillColourId)); g.strokePath (value, stroke);
    g.setColour (Colour (0xff342946)); g.fillEllipse (Rectangle<float> (rad * 1.45f, rad * 1.45f).withCentre (c));
    g.setColour (Colours::white); g.drawLine ({ c, c.getPointOnCircumference (rad * 0.65f, a) }, 2.5f);
  }
  void drawButtonBackground (Graphics& g, Button& b, const Colour& col, bool over, bool down) override
  {
    g.setColour (col.brighter (down ? 0.35f : over ? 0.18f : 0.0f));
    g.fillRoundedRectangle (b.getLocalBounds().toFloat(), 8);
  }
};

struct Editor : AudioProcessorEditor, Timer, FileDragAndDropTarget
{
  Look look;
  ~Editor() override { setLookAndFeel (nullptr); }
  TextButton styles[4] { TextButton ("Reverse bass"), TextButton ("Hard"), TextButton ("Short"), TextButton ("Tearout") };
  bool isInterestedInFileDrag (const StringArray& f) override { return File (f[0]).hasFileExtension ("wav;aif;aiff;flac"); }
  void filesDropped (const StringArray& f, int x, int) override { p.load (p.snareTab ? 3 : jlimit (0, 2, x * 3 / getWidth()), File (f[0])); }
  void mouseDown (const MouseEvent& e) override
  {
    if (e.mods.isPopupMenu() && e.y < 250) p.slot[p.snareTab ? 3 : jlimit (0, 2, e.x * 3 / getWidth())] = nullptr;
  }
  void style (int n)
  {
    static const float v[4][K] = {
      {0.9f,280,25,160,0.3f, 0.8f,2.0f,0.4f,8,1.5f},
      {1.0f,420,35,220,0.5f, 0.9f,1.2f,0.8f,20,2.8f},
      {1.0f,250,18,200,0.4f, 0.2f,3.5f,0.2f,4,1.3f},
      {1.0f,520,45,200,0.7f, 1.0f,0.6f,1.0f,26,3.2f,0.65f} };
    for (int i = 0; i < K; ++i)
    {
      auto* q = p.state.getParameter (specs[i].id);
      q->beginChangeGesture(); q->setValueNotifyingHost (q->convertTo0to1 (v[n][i])); q->endChangeGesture();
    }
  }
  Processor& p;
  Slider knobs[N]; Label labels[N];
  std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> att[N];
  TextButton arrows[6];
  TextButton play { "Play" }, random { "Randomize" }, tabs[2] { TextButton ("Kick"), TextButton ("Snare") };
  void showTab (bool snare)
  {
    p.snareTab = snare;
    for (int i = 0; i < N; ++i)
    {
      knobs[i].setVisible ((i >= K) == snare); labels[i].setVisible ((i >= K) == snare);
    }
    for (auto& b : styles) b.setVisible (! snare);
    for (int i : { 0, 1, 4, 5 }) arrows[i].setVisible (! snare);
    tabs[0].setToggleState (! snare, dontSendNotification); tabs[1].setToggleState (snare, dontSendNotification);
    repaint();
  }
  DragButton drag;

  Editor (Processor& proc) : AudioProcessorEditor (proc), p (proc)
  {
    for (int i = 0; i < N; ++i)
    {
      knobs[i].setSliderStyle (Slider::RotaryHorizontalVerticalDrag);
      knobs[i].setTextBoxStyle (Slider::TextBoxBelow, false, 70, 18);
      knobs[i].setColour (Slider::rotarySliderFillColourId, Colour (i < 5 ? 0xffff7a59 : i < K ? 0xffa98bff : 0xffffd166));
      labels[i].setText (specs[i].name, dontSendNotification);
      labels[i].setJustificationType (Justification::centred);
      addAndMakeVisible (knobs[i]); addAndMakeVisible (labels[i]);
      att[i] = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.state, specs[i].id, knobs[i]);
      knobs[i].textFromValueFunction = [] (double v) { return String (v, 2); };
      knobs[i].updateText();
    }
    play.onClick = [this] { p.preview = true; };
    random.onClick = [this]
    {
      for (auto& s : specs)
        if (auto* q = p.state.getParameter (s.id))
          if (((&s - specs) >= K) == p.snareTab && String (s.id) != "pvol" && String (s.id) != "tvol" && String (s.id) != "slvl")
          {
            q->beginChangeGesture();
            q->setValueNotifyingHost (Random::getSystemRandom().nextFloat());
            q->endChangeGesture();
          }
    };
    drag.setButtonText ("Drag WAV");
    drag.onDragOut = [this] { exportWav(); };
    for (auto* b : { (Button*) &play, (Button*) &random, (Button*) &drag }) addAndMakeVisible (b);
    for (int i = 0; i < 4; ++i) { addAndMakeVisible (styles[i]); styles[i].onClick = [this, i] { style (i); }; }
    for (int i = 0; i < 2; ++i)
    {
      addAndMakeVisible (tabs[i]); tabs[i].onClick = [this, i] { showTab (i == 1); };
      tabs[i].setColour (TextButton::buttonOnColourId, Colour (0xffd9573b));
    }
    for (int i = 0; i < 6; ++i)
    {
      addAndMakeVisible (arrows[i]); arrows[i].setButtonText (i % 2 ? ">" : "<");
      arrows[i].onClick = [this, i] { p.step (p.snareTab ? 3 : i / 2, i % 2 ? 1 : -1); };
    }
    setLookAndFeel (&look);
    setSize (750, 560);
    showTab (p.snareTab);
    startTimerHz (30);
  }
  void timerCallback() override { repaint (0, 0, getWidth(), 260); }

  void exportWav()
  {
    auto k = p.kick();
    AudioBuffer<float> b (1, (int) ((p.snareTab ? snareDur (k) : k.len) * 44100));
    for (int i = 0; i < b.getNumSamples(); ++i) b.setSample (0, i, p.snareTab ? snareAt (k, i / 44100.0) : kickAt (k, i / 44100.0));
    auto file = File::getSpecialLocation (File::tempDirectory)
                  .getChildFile ((p.snareTab ? "Snare_" : "Kick_") + String (Time::currentTimeMillis()) + ".wav");
    auto stream = file.createOutputStream();
    if (stream == nullptr) return;
    WavAudioFormat wav;
    std::unique_ptr<AudioFormatWriter> w (wav.createWriterFor (stream.get(), 44100, 1, 24, {}, 0));
    if (w == nullptr) return;
    stream.release();
    w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples());
    w.reset();
    DragAndDropContainer::performExternalDragDropOfFiles ({ file.getFullPathName() }, false, this);
  }
  void paint (Graphics& g) override
  {
    g.fillAll (Colour (0xff17121f));
    const bool snare = p.snareTab;
    auto k = p.kick();
    Rectangle<float> r (15, 50, getWidth() - 30.0f, 200);
    g.setColour (Colour (0xff221a2f)); g.fillRoundedRectangle (r, 10);
    g.setColour (Colour (0xff3a2e4f));
    for (int i = 1; i < 8; ++i) g.drawVerticalLine ((int) (r.getX() + r.getWidth() * i / 8), 56, 216);
    g.drawHorizontalLine (135, r.getX() + 6, r.getRight() - 6);

    g.setGradientFill (ColourGradient (Colour (snare ? 0xffffd166 : 0xffff7a59), r.getX(), 0,
                                       Colour (snare ? 0xffff7a59 : 0xffa98bff), r.getRight(), 0, false));
    const int w = (int) r.getWidth() - 12;
    for (int x = 0; x < w; ++x)
    {
      float lo = 0, hi = 0;
      for (int j = 0; j < 32; ++j)
      {
        double u = (x + j / 32.0) / w;
        float v = snare ? snareAt (k, u * snareDur (k)) : kickAt (k, u * k.len);
        lo = jmin (lo, v); hi = jmax (hi, v);
      }
      g.drawVerticalLine ((int) r.getX() + 6 + x, 135 - hi * 78, 135 - lo * 78 + 1);
    }

    for (int i = 0; i < N; ++i)
      if (knobs[i].isVisible())
      {
        g.setColour (Colour (0xff221a2f));
        g.fillRoundedRectangle (labels[i].getBounds().getUnion (knobs[i].getBounds()).reduced (3).toFloat(), 10);
      }

    g.setColour (Colours::white);
    g.setFont (22.0f); g.drawText ("Thump Forge", 15, 10, 140, 30, Justification::left);
    g.setFont (13.0f);
    g.setColour (Colour (0xffd6cce6));
    g.drawText (MidiMessage::getMidiNoteName (p.note, true, true, 4) + "  |  " + String (p.bpm.load(), 1) + " BPM",
                160, 10, 160, 30, Justification::left);
    static const char* names[] = { "Punch", "Click", "Tail", "Snare" };
    for (int i = snare ? 3 : 0; i < (snare ? 4 : 3); ++i)
    {
      auto* smp = p.slot[i].load();
      g.drawText (String (names[i]) + ": " + (smp ? File (smp->path).getFileName() : String ("drop a sample")),
                  snare ? 280 : 40 + i * 240, 225, 190, 20, Justification::centred);
    }
  }
  void resized() override
  {
    tabs[0].setBounds (325, 12, 80, 28); tabs[1].setBounds (409, 12, 80, 28);
    for (int i = 0; i < 6; ++i) arrows[i].setBounds (18 + (i / 2) * 240 + (i % 2) * 212, 225, 22, 20);
    random.setBounds (505, 12, 110, 28); play.setBounds (625, 12, 110, 28);
    for (int i = 0; i < N; ++i)
    {
      int j = i < K ? i : i - K, x = 15 + (j % 6) * 120, y = 260 + (j / 6) * 108;
      labels[i].setBounds (x, y, 120, 18); knobs[i].setBounds (x, y + 18, 120, 86);
    }
    drag.setBounds (15, 520, getWidth() - 30, 30);
    for (int i = 0; i < 4; ++i) styles[i].setBounds (15 + i * 181, 480, 177, 30);
  }
};
AudioProcessorEditor* Processor::createEditor() { return new Editor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor(); }
