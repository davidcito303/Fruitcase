// SPDX-License-Identifier: AGPL-3.0-or-later
#include "PluginEditor.h"
#include "PluginProcessor.h"

#include <map>

namespace fruitcase
{

namespace colours
{
const juce::Colour background { 0xff1e1f24 };
const juce::Colour bar        { 0xff2a2c33 };
const juce::Colour accent     { 0xfff2a33a };
}

FruitcaseEditor::FruitcaseEditor (FruitcaseProcessor& p) : AudioProcessorEditor (p), processor (p)
{
    picker.setTextWhenNothingSelected (FruitcaseProcessor::isInstrument() ? "Choose an FL generator..." : "Choose an FL effect...");
    picker.setTextWhenNoChoicesAvailable ("No FL plugins found");
    picker.onChange = [this] {
        const int idx = picker.getSelectedId() - 1;
        const auto& list = processor.getAvailablePlugins();
        if (idx < 0 || idx >= (int) list.size() || juce::String (list[(size_t) idx].id) == processor.getLoadedId()) return;
        detachHostedEditor();
        processor.loadPlugin (list[(size_t) idx]);
    };
    addAndMakeVisible (picker);

    presetButton.onClick = [this] { showPresetMenu(); };
    prevButton.onClick = [this] { stepPreset (-1); };
    nextButton.onClick = [this] { stepPreset (+1); };
    saveButton.onClick = [this] { savePresetAs(); };
    saveButton.setTooltip ("Save the current sound as an FL preset (.fst)");
    for (auto* b : { &prevButton, &presetButton, &nextButton, &saveButton })
    {
        b->setColour (juce::TextButton::buttonColourId, colours::background);
        addAndMakeVisible (b);
    }

    moreButton.onClick = [this] { showMoreMenu(); };
    moreButton.setColour (juce::TextButton::buttonColourId, colours::background);
    addAndMakeVisible (moreButton);
    updateButton.onClick = [this] { showUpdateMenu(); };
    updateButton.setColour (juce::TextButton::buttonColourId, colours::accent);
    updateButton.setColour (juce::TextButton::textColourOffId, colours::background);
    addChildComponent (updateButton);

    status.setColour (juce::Label::textColourId, juce::Colours::white.withAlpha (0.75f));
    status.setFont (juce::FontOptions (13.0f));
    addAndMakeVisible (status);

    processor.addChangeListener (this);
    processor.getUpdates().addChangeListener (this);
    processor.onHostedEditorResized = [this] (int w, int h) { fitToHostedEditor (w, h); };

    setSize (720, kBarHeight + 200);
    refresh();
    refreshUpdateButton();
    startTimer (50); // the FL editor can only be attached once we have a native window
}

FruitcaseEditor::~FruitcaseEditor()
{
    processor.onHostedEditorResized = nullptr;
    processor.removeChangeListener (this);
    processor.getUpdates().removeChangeListener (this);
    detachHostedEditor();
}

void FruitcaseEditor::paint (juce::Graphics& g)
{
    g.fillAll (colours::background);
    g.setColour (colours::bar);
    g.fillRect (getLocalBounds().removeFromTop (kBarHeight));

    if (! hostedEditorOpen)
    {
        auto area = getLocalBounds().withTrimmedTop (kBarHeight).reduced (24);
        g.setColour (colours::accent);
        g.setFont (juce::FontOptions (24.0f, juce::Font::bold));
        g.drawText (JucePlugin_Name, area.removeFromTop (36), juce::Justification::centredLeft);
        g.setColour (juce::Colours::white.withAlpha (0.6f));
        g.setFont (juce::FontOptions (14.0f));
        g.drawFittedText ("Pick a plugin above. Fruitcase uses the FL Studio plugins installed on this computer "
                          "and never changes how they handle licensing.",
                          area.removeFromTop (60), juce::Justification::topLeft, 3);
        g.setColour (juce::Colours::white.withAlpha (0.45f));
        g.setFont (juce::FontOptions (12.0f));
        g.drawFittedText (juce::String::fromUTF8 ("Fruitcase by MauriceVanMental. This version, with improvements from Fruit2Live, "
                                                  "\xc2\xa9 2026 davidcito303."),
                          area.removeFromTop (32), juce::Justification::topLeft, 2);
    }
}

void FruitcaseEditor::resized()
{
    auto bar = getLocalBounds().removeFromTop (kBarHeight).reduced (8, 7);
    moreButton.setBounds (bar.removeFromRight (30));
    bar.removeFromRight (4);
    // In a narrow window the update button takes some width from the pickers, so the status stays readable.
    const bool tight = updateButton.isVisible() && getWidth() < 800;
    if (updateButton.isVisible())
    {
        updateButton.setBounds (bar.removeFromRight (124));
        bar.removeFromRight (4);
    }
    picker.setBounds (bar.removeFromLeft (tight ? 165 : 200));
    bar.removeFromLeft (8);
    prevButton.setBounds (bar.removeFromLeft (26));
    presetButton.setBounds (bar.removeFromLeft (tight ? 145 : 180));
    nextButton.setBounds (bar.removeFromLeft (26));
    bar.removeFromLeft (4);
    saveButton.setBounds (bar.removeFromLeft (46));
    bar.removeFromLeft (10);
    status.setBounds (bar);
    if (hostedEditorOpen)
        if (auto* h = processor.getHosted())
            h->moveEditor (0, (int) std::lround (kBarHeight * physicalScale()));
}

void FruitcaseEditor::refresh()
{
    picker.clear (juce::dontSendNotification);
    const auto& list = processor.getAvailablePlugins();
    const auto loaded = processor.getLoadedId();
    for (size_t i = 0; i < list.size(); ++i)
    {
        picker.addItem (juce::String (list[i].id), (int) i + 1);
        if (juce::String (list[i].id) == loaded) picker.setSelectedId ((int) i + 1, juce::dontSendNotification);
    }
    if (noticeTicks == 0) status.setText (processor.getStatusText(), juce::dontSendNotification);
    status.setTooltip (processor.getStatusText());

    const auto& presets = processor.getPresets();
    const int cur = processor.getCurrentPreset();
    const auto name = processor.getPresetName();
    presetButton.setButtonText (cur >= 0 ? juce::String (presets[(size_t) cur].name)
                                : name.isNotEmpty() ? name
                                : presets.empty() ? juce::String ("No presets") : juce::String ("Presets"));
    for (auto* b : { &prevButton, &presetButton, &nextButton }) b->setEnabled (! presets.empty());
    auto* hosted = processor.getHosted();
    saveButton.setEnabled (hosted != nullptr && ! hosted->isCrashed());
    repaint();
}

void FruitcaseEditor::changeListenerCallback (juce::ChangeBroadcaster* source)
{
    if (source == &processor.getUpdates())
    {
        refreshUpdateButton();
        return;
    }
    // Re-attach the FL editor only when a different plugin instance is loaded (not on preset changes).
    if (processor.getHosted() != attachedPlugin) detachHostedEditor();
    refresh();
    attachHostedEditor();
}

void FruitcaseEditor::timerCallback()
{
    if (! hostedEditorOpen && processor.getHosted() != nullptr) attachHostedEditor();
    if (noticeTicks > 0 && --noticeTicks == 0) status.setText (processor.getStatusText(), juce::dontSendNotification);
    if (processor.getUpdates().getState() == update::UpdateChecker::State::downloading) refreshUpdateButton(); // percent
}

// --- updates ---------------------------------------------------------------------------------------

void FruitcaseEditor::showNotice (const juce::String& text)
{
    status.setText (text, juce::dontSendNotification);
    noticeTicks = 6000 / 50;
}

void FruitcaseEditor::refreshUpdateButton()
{
    using Checker = update::UpdateChecker;
    auto& u = processor.getUpdates();
    const auto& offer = u.getUpdate();
    if (offer)
        updateButton.setButtonText (u.getState() == Checker::State::downloading
                                        ? "Downloading " + juce::String (u.getDownloadPercent()) + "%"
                                        : (u.isInstallerReady() ? "Install " : "Update to ") + offer->version);
    if (updateButton.isVisible() != offer.has_value())
    {
        updateButton.setVisible (offer.has_value());
        resized();
    }

    if (askedForCheck && u.getState() == Checker::State::idle)
    {
        askedForCheck = false;
        if (u.getLastOutcome() == Checker::Outcome::upToDate) showNotice ("Fruitcase is up to date");
        if (u.getLastOutcome() == Checker::Outcome::checkFailed) showNotice ("Could not check for updates");
        if (u.getLastOutcome() == Checker::Outcome::downloadFailed) showNotice ("The download failed");
    }
}

void FruitcaseEditor::showUpdateMenu()
{
    auto& u = processor.getUpdates();
    if (! u.getUpdate() || u.getState() != update::UpdateChecker::State::idle) return;
    const auto info = *u.getUpdate();

    enum { getIt = 1, whatsNew, skip };
    juce::PopupMenu menu;
   #if JUCE_WINDOWS
    if (u.isInstallerReady())
    {
        menu.addSectionHeader ("Save your project first. The DAW has to close.");
        menu.addItem (getIt, "Start the installer");
    }
    else
        menu.addItem (getIt, "Download Fruitcase " + info.version);
   #endif
    menu.addItem (whatsNew, "What's new (opens your browser)");
    menu.addSeparator();
    menu.addItem (skip, "Skip this version");
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (updateButton),
                        [safe = juce::Component::SafePointer<FruitcaseEditor> (this), info] (int result) {
                            if (safe == nullptr) return;
                            auto& updates = safe->processor.getUpdates();
                            if (result == whatsNew) juce::URL (info.pageUrl()).launchInDefaultBrowser();
                            if (result == skip) updates.skipUpdate();
                            if (result != getIt) return;
                            if (! updates.isInstallerReady())
                            {
                                safe->askedForCheck = true;
                                updates.download();
                            }
                            else if (! updates.startInstaller() && safe != nullptr)
                                safe->showNotice ("The installer didn't start");
                        });
}

// No update check here: the official installer would replace this version, and its improvements with it.
void FruitcaseEditor::showMoreMenu()
{
    enum { author = 1, website };
    juce::PopupMenu menu;
    menu.addSectionHeader ("Fruitcase " + processor.getUpdates().getCurrentVersion() + ", davidcito303's version");
    menu.addItem (author, juce::String::fromUTF8 ("Improvements \xc2\xa9 2026 davidcito303"));
    menu.addItem (website, "Original Fruitcase by MauriceVanMental");
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (moreButton), [] (int result) {
        if (result == author) juce::URL ("https://github.com/davidcito303").launchInDefaultBrowser();
        if (result == website) juce::URL (update::releasesPageUrl()).launchInDefaultBrowser();
    });
}

void FruitcaseEditor::showPresetMenu()
{
    const auto& presets = processor.getPresets();
    if (presets.empty()) return;

    // One submenu per category (subfolder); user presets get their own top-level submenu.
    juce::PopupMenu root;
    std::map<juce::String, juce::PopupMenu> factory, user;
    std::vector<size_t> topLevel;
    for (size_t i = 0; i < presets.size(); ++i)
    {
        const auto& p = presets[i];
        const bool ticked = (int) i == processor.getCurrentPreset();
        if (p.category.empty() && ! p.user) topLevel.push_back (i);
        else (p.user ? user : factory)[juce::String (p.category.empty() ? "(top)" : p.category)].addItem ((int) i + 1, p.name, true, ticked);
    }
    for (auto& [name, menu] : factory) root.addSubMenu (name, menu);
    if (! topLevel.empty()) root.addSeparator();
    for (auto i : topLevel) root.addItem ((int) i + 1, presets[i].name, true, (int) i == processor.getCurrentPreset());
    if (! user.empty())
    {
        juce::PopupMenu userMenu;
        for (auto& [name, menu] : user) userMenu.addSubMenu (name, menu);
        root.addSeparator();
        root.addSubMenu ("User presets", userMenu);
    }

    root.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (presetButton),
                        [safe = juce::Component::SafePointer<FruitcaseEditor> (this)] (int result) {
                            if (safe != nullptr && result > 0) safe->processor.loadPreset (result - 1);
                        });
}

void FruitcaseEditor::stepPreset (int delta)
{
    const int n = (int) processor.getPresets().size();
    if (n == 0) return;
    const int cur = processor.getCurrentPreset();
    processor.loadPreset (cur < 0 ? (delta > 0 ? 0 : n - 1) : (cur + delta + n) % n);
}

void FruitcaseEditor::savePresetAs()
{
    if (processor.getHosted() == nullptr) return;

    // Open inside the user's FL preset folder for this plugin, where FL's own "Save preset as" starts and
    // where the preset menu lists user presets. Create it first (else the dialog opens elsewhere and the
    // preset lands outside the menu); folders we created are removed again if they stay empty.
    const auto folder = processor.getUserPresetFolder();
    std::vector<std::filesystem::path> created;
    if (folder != juce::File()) created = flhost::createFolders (std::filesystem::path (folder.getFullPathName().toWideCharPointer()));
    const auto name = processor.getPresetName().isNotEmpty() ? processor.getPresetName() : juce::String ("New preset");
    const auto start = folder.isDirectory() ? folder.getChildFile (juce::File::createLegalFileName (name) + ".fst") : juce::File();

    saveChooser = std::make_unique<juce::FileChooser> ("Save FL preset", start, "*.fst");
    saveChooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles
                                  | juce::FileBrowserComponent::warnAboutOverwriting,
                              [safe = juce::Component::SafePointer<FruitcaseEditor> (this), created] (const juce::FileChooser& fc) {
                                  auto file = fc.getResult();
                                  if (safe != nullptr && file != juce::File())
                                  {
                                      if (! file.hasFileExtension ("fst")) file = file.withFileExtension ("fst");
                                      safe->processor.savePreset (file);
                                  }
                                  flhost::removeFoldersIfEmpty (created); // cancelled or saved elsewhere
                              });
}

double FruitcaseEditor::physicalScale() const
{
    if (auto* peer = getPeer()) return peer->getPlatformScaleFactor() * getDesktopScaleFactor();
    return 1.0;
}

void FruitcaseEditor::attachHostedEditor()
{
    auto* h = processor.getHosted();
    auto* peer = getPeer();
    if (h == nullptr || peer == nullptr || hostedEditorOpen) return;

    hostedEditorOpen = h->openEditor (peer->getNativeHandle());
    if (! hostedEditorOpen) return;
    attachedPlugin = h;

    h->moveEditor (0, (int) std::lround (kBarHeight * physicalScale()));
    int w = 0, hh = 0;
    if (h->editorSize (w, hh)) fitToHostedEditor (w, hh);
    repaint();
}

void FruitcaseEditor::detachHostedEditor()
{
    if (! hostedEditorOpen) return;
    if (auto* h = processor.getHosted(); h != nullptr && h == attachedPlugin) h->closeEditor();
    hostedEditorOpen = false;
    attachedPlugin = nullptr;
}

void FruitcaseEditor::fitToHostedEditor (int physicalW, int physicalH)
{
    const double s = physicalScale();
    setSize (std::max (720, (int) std::ceil (physicalW / s)), kBarHeight + (int) std::ceil (physicalH / s));
}

} // namespace fruitcase
