// Plugin code and editors live in this process, never in the mixer controller.
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_extra/juce_gui_extra.h>
#include <pipewire/pipewire.h>
#include <pipewire/filter.h>
#include <spa/param/latency-utils.h>
#include <atomic>
#include <mutex>
#include <iostream>
#include <cmath>
#include <unistd.h>
#include <sys/stat.h>
#include "../trusted_path.h"
#include "wider_controls.h"
#include "autotune_controls.h"
#include "rack_look_and_feel.h"
using namespace juce;
namespace {
constexpr int maxFrames=8192;
struct Slot { PluginDescription description;std::unique_ptr<AudioPluginInstance> plugin;bool bypass=false;AudioBuffer<float> audio; };
using voicemixer::WiderControls;
using voicemixer::RackLookAndFeel;
namespace role=voicemixer::rack_role;
// Set by --render-ui. Photographing the rack must not need PipeWire: without
// this, Rack's constructor quits the whole app on a failed connection before
// the flag is ever read, and a UI review would create a node in the user's
// live graph.
bool renderOnly=false;
struct Editor : DocumentWindow {
    bool deferAutosave=false;
    Editor(AudioPluginInstance& p,bool generic=false,bool original=false):DocumentWindow(p.getName()+(generic?" - Parameters":""),rack_theme::colour(rack_theme::bg),DocumentWindow::closeButton){setUsingNativeTitleBar(true);AudioProcessorEditor* content=nullptr;
        if(!generic&&!original&&p.getName().equalsIgnoreCase("Wider"))content=new WiderControls(p);
        else if(!generic&&!original&&p.getName().equalsIgnoreCase("Auto-Tune Pro"))content=new voicemixer::AutoTuneControls(p);
        else content=!generic&&p.hasEditor()?p.createEditorIfNeeded():new GenericAudioProcessorEditor(p);
        deferAutosave=!generic&&(original||(!p.getName().equalsIgnoreCase("Wider")&&!p.getName().equalsIgnoreCase("Auto-Tune Pro")));
        setContentOwned(content,true);centreWithSize(getWidth(),getHeight());setVisible(true);}
    void closeButtonPressed() override{setVisible(false);}
};
class Rack final : public Component,private Timer,private AudioProcessorListener {
public:
    File folder;String nodeName,title;AudioPluginFormatManager formats;
    std::vector<Slot> slots;std::vector<std::unique_ptr<Editor>> editors;
    std::mutex mutex;MidiBuffer midi;AudioBuffer<float> storage{2,maxFrames};
    pw_thread_loop* loop=nullptr;pw_filter* filter=nullptr;void* ports[4]{};
    std::atomic<double> requestedRate{48000},rate{48000};
    std::atomic<bool> failed{false},streaming{false},stateDirty{true};
    std::atomic<uint64_t> callbacks{0};uint64_t lastCallbacks=0,heartbeatSequence=0;int stalledTicks=0;
    RackLookAndFeel look;int rulerX[3]{-1,-1,-1};bool statusIsMessage=false;
    TextButton hideButton{"Hide rack"};
    TextButton add{"Add VST3 / LADSPA"},remove{"Remove"},edit{"Open editor"},parameters{"Parameters"},original{"Plugin UI"},bypass{"Bypass"},up{"Move up"},down{"Move down"};
    ComboBox list;Label status;std::unique_ptr<FileChooser> chooser;int ticks=0,operationDepth=0;bool saving=false,editorWasOpen=false,incompleteLoad=false;
    explicit Rack(File dir,String node,String label):folder(dir),nodeName(node),title(label){
        setLookAndFeel(&look);
        // The rack folder holds plugin paths and saved plugin state, which are
        // this user's alone; it is created here and by the console, never shared.
        if(folder.createDirectory())::chmod(folder.getFullPathName().toUTF8(),0700);
        formats.addDefaultFormats();
        publishVisibility(false);
        // Four jobs in one row: manage the rack, inspect the plugin, change its
        // state, reorder it. The component ID is the job, so the look-and-feel
        // draws the difference and no button carries its own colours.
        add.setComponentID(role::primary);
        remove.setComponentID(role::destructive);
        bypass.setComponentID(role::toggle);
        up.setComponentID(role::secondary);down.setComponentID(role::secondary);
        hideButton.setComponentID(role::quiet);
        for(auto* b:{&add,&remove,&edit,&parameters,&original,&bypass,&up,&down})addAndMakeVisible(b);
        addAndMakeVisible(hideButton);hideButton.onClick=[this]{if(hide)hide();};
        addAndMakeVisible(list);addAndMakeVisible(status);
        list.onChange=[this]{refreshChrome();};
        status.setText("Stereo insert - native VST3 / LADSPA - Windows VST3 via yabridge",dontSendNotification);styleStatus();
        add.onClick=[this]{choose();};remove.onClick=[this]{change(0);};bypass.onClick=[this]{change(1);};up.onClick=[this]{change(2);};down.onClick=[this]{change(3);};edit.onClick=[this]{openEditor();};parameters.onClick=[this]{openEditor(true);};original.onClick=[this]{openEditor(false,true);};
        load();refreshList();setSize(850,190);startAudio();startTimer(250);
    }
    ~Rack() override{setLookAndFeel(nullptr);stopTimer();if(loop){pw_thread_loop_stop(loop);if(filter)pw_filter_destroy(filter);pw_thread_loop_destroy(loop);}save();editors.clear();for(auto& s:slots){s.plugin->removeListener(this);s.plugin->releaseResources();}}
    void paint(Graphics& g) override{
        g.fillAll(rack_theme::colour(rack_theme::bg));
        const auto lead=rack_theme::font(rack_theme::type::section,true);
        const auto leadWidth=juce::roundToInt(lead.getStringWidthFloat(title));
        g.setFont(lead);g.setColour(rack_theme::colour(rack_theme::ink));
        g.drawText(title,rack_theme::gutter,7,leadWidth+2,26,Justification::centredLeft,false);
        // The node name is the title. "Plugin rack" only says which window this
        // is, so it drops a step in size and the muted colour.
        g.setFont(rack_theme::font(rack_theme::type::label));g.setColour(rack_theme::colour(rack_theme::inkMuted));
        g.drawText(" - Plugin rack",rack_theme::gutter+leadWidth,8,200,26,Justification::centredLeft,false);
        g.setColour(rack_theme::colour(rack_theme::border));
        g.fillRect(rack_theme::gutter,40,getWidth()-2*rack_theme::gutter,1);
        // Rulers mark the four clusters in the action row.
        for(int x:rulerX)if(x>=0){g.setColour(rack_theme::colour(rack_theme::border));g.fillRect(x,96,1,14);}
    }
    bool keyPressed(const KeyPress& key) override{if(key==KeyPress::escapeKey){if(hide)hide();return true;}return false;}
    // Offscreen capture for design review, mirroring the Qt console's
    // --screenshot: paints this component and its children into a PNG with no
    // native peer, so it needs no display and opens no window on the user's
    // desktop. Layout comes from resized(), which setBounds() triggers.
    // This vendored JUCE ships image *readers* only, so emit raw ARGB and let
    // the caller convert it (tests/shot_rack.py wraps this with PIL). Header is
    // two int32s: width, height.
    bool captureTo(File file,int w=850,int h=190){
        Image img(Image::ARGB,w,h,false); Graphics g(img);
        const Rectangle<int> previous=getBounds();
        setBounds(0,0,w,h);
        paintEntireComponent(g,false);
        setBounds(previous);
        MemoryOutputStream m;
        m.writeInt(w); m.writeInt(h);
        for(int y=0;y<h;++y) for(int x=0;x<w;++x){
            const Colour c=img.getPixelAt(x,y);
            m.writeByte((uint8)c.getRed()); m.writeByte((uint8)c.getGreen());
            m.writeByte((uint8)c.getBlue()); m.writeByte((uint8)c.getAlpha());
        }
        FileOutputStream out(file);
        if(!out.openedOk())return false;
        out.write(m.getData(),(size_t)m.getDataSize());
        out.flush();
        return true;
    }
    void resized() override{
        const int w=getWidth(),edge=rack_theme::gutter,rowY=88,rowH=30,gap=6,rulerGap=10;
        // Widths follow the text instead of the old 155/100/83 guesses, so the
        // row ends at the right edge rather than 150px short of it.
        const int hideWidth=voicemixer::rack_metrics::buttonWidth(hideButton,12);
        hideButton.setBounds(w-edge-hideWidth,8,hideWidth,24);
        list.setBounds(edge,48,w-2*edge,32);
        auto width=[](TextButton& b){return voicemixer::rack_metrics::buttonWidth(b);};
        const int upW=width(up),downW=width(down);
        const int manageW=width(add)+gap+width(remove);
        const int inspectW=width(edit)+gap+width(parameters)+gap+width(original);
        const int stateW=width(bypass),orderW=upW+gap+downW;
        // Spread what the text does not need evenly across the three rulers, so
        // the clusters are separated by the same amount and nothing sits in a
        // pocket of dead space at either end.
        const int slack=juce::jmax(0,w-2*edge-manageW-inspectW-stateW-orderW-3*(1+2*rulerGap));
        const int clusterGap=rulerGap+slack/3;
        int x=edge,ruler=0;
        auto place=[&](TextButton& b){const int bw=width(b);b.setBounds(x,rowY,bw,rowH);x+=bw;};
        place(add);x+=gap;place(remove);x+=clusterGap;
        rulerX[ruler++]=x;x+=1+clusterGap;
        place(edit);x+=gap;place(parameters);x+=gap;place(original);x+=clusterGap;
        rulerX[ruler++]=x;x+=1+clusterGap;
        place(bypass);x+=clusterGap;
        rulerX[ruler++]=x;
        const int orderX=w-edge-orderW;
        up.setBounds(orderX,rowY,upW,rowH);
        down.setBounds(orderX+upW+gap,rowY,downW,rowH);
        status.setBounds(edge,132,w-2*edge,40);
    }
    // A caption is a standing hint and a report is an event. One Label serves
    // both, so the two get different size and colour rather than the same grey.
    void styleStatus(){status.setFont(rack_theme::font(statusIsMessage?rack_theme::type::label:rack_theme::type::value));status.setColour(Label::textColourId,rack_theme::colour(statusIsMessage?rack_theme::ink:rack_theme::inkMuted));}
    void report(String s){statusIsMessage=true;styleStatus();status.setText(s,dontSendNotification);std::cerr<<s<<'\n';}
    // The slot bar shows the selected slot's state: a pip and the text colour
    // say bypassed, so the combo is not just a bar that happens to hold text.
    void refreshChrome(){
        const int i=list.getSelectedId()-1;const bool has=i>=0&&i<int(slots.size());const bool off=has&&slots[i].bypass;
        list.setColour(ComboBox::buttonColourId,has?rack_theme::colour(off?rack_theme::warn:rack_theme::accent):Colours::transparentBlack);
        list.setColour(ComboBox::textColourId,rack_theme::colour(off?rack_theme::warn:rack_theme::ink));
        // The dot follows the slot's signal state; with nothing selected it has
        // no state to show, so it steps down with the label.
        bypass.setColour(TextButton::textColourOffId,rack_theme::colour(has?rack_theme::inkSecondary:rack_theme::inkMuted));
        bypass.setColour(TextButton::textColourOnId,rack_theme::colour(rack_theme::warn));
        bypass.setToggleState(off,dontSendNotification);
        list.repaint();
    }
    void publishVisibility(bool visible){
        auto* info=new DynamicObject;info->setProperty("pid",int64(getpid()));info->setProperty("visible",visible);
        TemporaryFile tmp(folder.getChildFile("visibility.json"));if(tmp.getFile().replaceWithText(JSON::toString(var(info))))tmp.overwriteTargetFileWithTemporary();
    }
    bool instantiate(const PluginDescription& d,const String& state,bool disabled){
        Operation operation(*this,"load "+d.name);
        String error;auto p=formats.createPluginInstance(d,rate,maxFrames,error);
        if(!p){report("Could not load "+d.name+": "+error);return false;}
        p->enableAllBuses();auto layout=p->getBusesLayout();
        if(layout.inputBuses.isEmpty()||layout.outputBuses.isEmpty()){report(d.name+": only audio effects with input and output buses are supported");return false;}
        // Keep auxiliary buses allocated: some bridged plugins access their
        // buffers even when the bus was disabled. Unconnected inputs get silence.
        layout.inputBuses.set(0,AudioChannelSet::stereo());layout.outputBuses.set(0,AudioChannelSet::stereo());
        if(!p->setBusesLayout(layout)){report(d.name+": this effect does not support stereo input/output");return false;}
        if(state.isNotEmpty()){MemoryBlock data;if(data.fromBase64Encoding(state))p->setStateInformation(data.getData(),int(data.getSize()));}
        p->setRateAndBufferSizeDetails(rate,maxFrames);p->prepareToPlay(rate,maxFrames);p->addListener(this);stateDirty=true;
        const int channels=jmax(2,p->getTotalNumInputChannels(),p->getTotalNumOutputChannels());
        if(channels>16){p->removeListener(this);p->releaseResources();report(d.name+": more than 16 internal channels are not supported");return false;}
        std::lock_guard<std::mutex> guard(mutex);slots.push_back({d,std::move(p),disabled,AudioBuffer<float>(channels,maxFrames)});return true;
    }
    void load(){
        auto doc=JSON::parse(folder.getChildFile("rack.json"));const auto items=doc["plugins"];
        const String quarantined=folder.getChildFile("loading.txt").loadFileAsString();
        if(auto* a=items.getArray())for(const auto& item:*a){
            auto xml=parseXML(item["description"].toString());PluginDescription d;if(!xml||!d.loadFromXml(*xml)){incompleteLoad=true;continue;}
            // rack.json is read back from disk, so its paths are untrusted like a profile's: a library anyone could plant or replace is refused before anything is opened. The resolved path is the one that gets loaded — opening the stored spelling would let whoever owns a symlink on the way retarget it after the check.
            const auto trusted=trustedPathOf(d.fileOrIdentifier.toRawUTF8());
            if(trusted.empty()){incompleteLoad=true;report("Refused "+d.name+": "+d.fileOrIdentifier+" is not an installed plugin location; move it into ~/.vst3, ~/.ladspa or the matching system folder");continue;}
            d.fileOrIdentifier=String::fromUTF8(trusted.c_str());
            if(d.createIdentifierString()==quarantined){incompleteLoad=true;report("Skipped a plugin that previously crashed while loading: "+d.name);continue;}
            folder.getChildFile("loading.txt").replaceWithText(d.createIdentifierString());
            if(!instantiate(d,item["state"].toString(),bool(item["bypass"])))incompleteLoad=true;
            folder.getChildFile("loading.txt").deleteFile();
        }
    }
    void pulse(){
        auto* info=new DynamicObject;info->setProperty("pid",int64(getpid()));info->setProperty("sequence",int64(++heartbeatSequence));
        TemporaryFile tmp(folder.getChildFile("heartbeat.json"));if(tmp.getFile().replaceWithText(JSON::toString(var(info))))tmp.overwriteTargetFileWithTemporary();
    }
    struct Operation {
        Rack& rack;String phase;double started=Time::getMillisecondCounterHiRes();
        Operation(Rack& r,String label):rack(r),phase(std::move(label)){
            if(rack.operationDepth++==0){
                auto* info=new DynamicObject;info->setProperty("pid",int64(getpid()));info->setProperty("phase",phase);
                TemporaryFile tmp(rack.folder.getChildFile("busy.json"));if(tmp.getFile().replaceWithText(JSON::toString(var(info))))tmp.overwriteTargetFileWithTemporary();
            }
            std::cerr<<"Rack operation begin: "<<phase<<std::endl;
        }
        ~Operation(){
            std::cerr<<"Rack operation end: "<<phase<<" ("<<int(Time::getMillisecondCounterHiRes()-started)<<" ms)"<<std::endl;
            if(--rack.operationDepth==0){rack.pulse();rack.folder.getChildFile("busy.json").deleteFile();}
        }
    };
    void audioProcessorParameterChanged(AudioProcessor*,int,float) override{stateDirty=true;}
    void audioProcessorChanged(AudioProcessor*,const AudioProcessorListener::ChangeDetails&) override{stateDirty=true;}
    bool save(){
        if(saving||incompleteLoad)return false;ScopedValueSetter<bool> savingGuard(saving,true);
        Operation operation(*this,"save state");stateDirty=false;
        // Slot edits and saving both run on the message thread. Do not hold
        // the rack/audio lock while invoking plugin state APIs: a bridged
        // plugin may need its audio thread to complete the state request.
        Array<var> a;
        for(auto& s:slots){MemoryBlock data;s.plugin->getStateInformation(data);auto* o=new DynamicObject;o->setProperty("description",s.description.createXml()->toString());o->setProperty("state",data.toBase64Encoding());o->setProperty("bypass",s.bypass);a.add(var(o));}
        auto* root=new DynamicObject;root->setProperty("plugins",a);const String text=JSON::toString(var(root));if(folder.getChildFile("rack.json").loadFileAsString()==text)return true;const bool ok=writePrivate(folder.getChildFile("rack.json"),text);if(!ok)stateDirty=true;return ok;
    }
    // Owner-only before it replaces the live copy: saved states carry plugin
    // paths and presets, and a default umask would leave them readable by every
    // local user. The temporary file is renamed into place, so its mode is kept.
    static bool writePrivate(File target,const String& text){
        TemporaryFile tmp(target);
        return tmp.getFile().replaceWithText(text)&&::chmod(tmp.getFile().getFullPathName().toUTF8(),0600)==0&&tmp.overwriteTargetFileWithTemporary();
    }
    void choose(){
        chooser=std::make_unique<FileChooser>("Select a Linux VST3 bundle or yabridge VST3 wrapper",File::getSpecialLocation(File::userHomeDirectory).getChildFile(".vst3"),"*.vst3;*.so",false);
        chooser->launchAsync(FileBrowserComponent::openMode|FileBrowserComponent::canSelectFiles|FileBrowserComponent::canSelectDirectories,[this](const FileChooser& f){
            auto file=f.getResult();if(!file.exists()||saving)return;
            Operation operation(*this,"scan plugin");
            OwnedArray<PluginDescription> found;for(int i=0;i<formats.getNumFormats();++i)formats.getFormat(i)->findAllTypesForFile(found,file.getFullPathName());
            if(found.isEmpty()){report("No supported Linux plugin found. Windows .dll/.vst3 files need yabridge first.");return;}
            if(found.size()>1){report("This bundle contains multiple effects; the first audio effect will be loaded.");}
            // Save the existing chain before any third-party code is executed.
            save();folder.getChildFile("loading.txt").replaceWithText(found[0]->createIdentifierString());
            if(instantiate(*found[0],{},false)){save();publishLatency();refreshList();list.setSelectedId(int(slots.size()));report("Added "+found[0]->name);}
            folder.getChildFile("loading.txt").deleteFile();
        });
    }
    void refreshList(){int selected=list.getSelectedId();list.clear(dontSendNotification);int id=1;for(const auto& s:slots)list.addItem(String(id)+". "+s.description.name+(s.bypass?" [bypassed]":""),id),++id;list.setSelectedId(jlimit(1,jmax(1,int(slots.size())),selected),dontSendNotification);list.setTextWhenNothingSelected("Empty rack - audio passes through");refreshChrome();}
    void change(int action){
        if(saving)return;
        const int i=list.getSelectedId()-1;if(i<0||i>=int(slots.size()))return;editors.clear();
        {std::lock_guard<std::mutex> guard(mutex);if(action==0){slots[i].plugin->removeListener(this);slots[i].plugin->releaseResources();slots.erase(slots.begin()+i);}else if(action==1)slots[i].bypass=!slots[i].bypass;else if(action==2&&i>0)std::swap(slots[i],slots[i-1]);else if(action==3&&i+1<int(slots.size()))std::swap(slots[i],slots[i+1]);}
        save();refreshList();publishLatency();
    }
    void openEditor(bool generic=false,bool original=false){if(saving)return;Operation operation(*this,"open editor");const int i=list.getSelectedId()-1;if(i<0||i>=int(slots.size()))return;editors.clear();editors.push_back(std::make_unique<Editor>(*slots[i].plugin,generic,original));}
    void publishLatency(){
        if(!filter)return;int samples=0;for(auto& s:slots)if(!s.bypass)samples+=s.plugin->getLatencySamples();
        uint8_t data[256];spa_pod_builder builder=SPA_POD_BUILDER_INIT(data,sizeof(data));spa_process_latency_info info{};info.rate=samples;
        const spa_pod* param=spa_process_latency_build(&builder,SPA_PARAM_ProcessLatency,&info);
        pw_thread_loop_lock(loop);pw_filter_update_params(filter,nullptr,&param,1);pw_thread_loop_unlock(loop);
    }
    static void process(void* data,spa_io_position* pos){
        auto& self=*static_cast<Rack*>(data);self.callbacks.fetch_add(1,std::memory_order_relaxed);if(!pos||!pos->clock.rate.num)return;const auto n=pos->clock.duration;
        float* in[2];float* out[2];for(int c=0;c<2;++c){in[c]=static_cast<float*>(pw_filter_get_dsp_buffer(self.ports[c],n));out[c]=static_cast<float*>(pw_filter_get_dsp_buffer(self.ports[c+2],n));}
        if(!out[0]||!out[1])return;
        for(int c=0;c<2;++c){if(in[c])std::memcpy(out[c],in[c],n*sizeof(float));else std::memset(out[c],0,n*sizeof(float));}
        const double rate=pos->clock.rate.denom/double(pos->clock.rate.num);self.requestedRate=rate;
        if(n>maxFrames||rate!=self.rate)return;
        std::unique_lock<std::mutex> guard(self.mutex,std::try_to_lock);if(!guard.owns_lock())return;
        AudioBuffer<float> block(out,2,int(n));ScopedNoDenormals noDenormals;self.midi.clear();
        for(auto& s:self.slots)if(!s.bypass){
            const int channels=s.audio.getNumChannels();
            if(channels==2){s.plugin->processBlock(block,self.midi);continue;}
            s.audio.clear(0,int(n));
            for(int c=0;c<2;++c)s.audio.copyFrom(c,0,out[c],int(n));
            AudioBuffer<float> expanded(s.audio.getArrayOfWritePointers(),channels,int(n));
            s.plugin->processBlock(expanded,self.midi);
            for(int c=0;c<2;++c)std::memcpy(out[c],s.audio.getReadPointer(c),n*sizeof(float));
        }
        // Plugins may produce invalid samples or excessive output. Retain the
        // existing bus limiter as the final stage, and stop NaNs here.
        for(int c=0;c<2;++c)for(uint32_t i=0;i<n;++i)if(!std::isfinite(out[c][i]))out[c][i]=0;
    }
    void startAudio(){
        if(renderOnly)return;
        pw_init(nullptr,nullptr);loop=pw_thread_loop_new("mixer-plugins",nullptr);
        static const pw_filter_events events=[](){pw_filter_events e{};e.version=PW_VERSION_FILTER_EVENTS;e.process=&Rack::process;e.state_changed=[](void* d,pw_filter_state,pw_filter_state s,const char*){auto& rack=*static_cast<Rack*>(d);rack.streaming=s==PW_FILTER_STATE_STREAMING;if(s==PW_FILTER_STATE_ERROR)rack.failed=true;};return e;}();
        filter=pw_filter_new_simple(pw_thread_loop_get_loop(loop),title.toRawUTF8(),pw_properties_new(PW_KEY_NODE_NAME,nodeName.toRawUTF8(),PW_KEY_NODE_DESCRIPTION,title.toRawUTF8(),PW_KEY_MEDIA_TYPE,"Audio",PW_KEY_MEDIA_CATEGORY,"Filter",PW_KEY_MEDIA_ROLE,"DSP",PW_KEY_MEDIA_CLASS,"Audio/Filter",PW_KEY_NODE_AUTOCONNECT,"false",PW_KEY_NODE_RATE,"1/48000",nullptr),&events,this);
        for(int i=0;i<4;++i)ports[i]=pw_filter_add_port(filter,i<2?PW_DIRECTION_INPUT:PW_DIRECTION_OUTPUT,PW_FILTER_PORT_FLAG_MAP_BUFFERS,1,pw_properties_new(PW_KEY_FORMAT_DSP,"32 bit float mono audio",PW_KEY_PORT_NAME,i==0?"input_FL":i==1?"input_FR":i==2?"output_FL":"output_FR",PW_KEY_AUDIO_CHANNEL,i%2==0?"FL":"FR",nullptr),nullptr,0);
        if(pw_filter_connect(filter,PW_FILTER_FLAG_RT_PROCESS,nullptr,0)<0||pw_thread_loop_start(loop)<0)failed=true;
        publishLatency();
    }
    std::function<void()> show,hide;
    void timerCallback() override{
        if(failed){report("PipeWire connection failed; close and reopen the rack");stopTimer();JUCEApplication::quit();return;}
        if(folder.getChildFile("hide.request").existsAsFile()){folder.getChildFile("hide.request").deleteFile();if(hide)hide();}
        if(folder.getChildFile("show.request").existsAsFile()){folder.getChildFile("show.request").deleteFile();if(show)show();}
        if(folder.getChildFile("quit.request").existsAsFile()){folder.getChildFile("quit.request").deleteFile();JUCEApplication::quit();return;}
        const auto saveRequest=folder.getChildFile("save.request");
        if(saveRequest.existsAsFile()){
            const String token=saveRequest.loadFileAsString();saveRequest.deleteFile();const bool ok=save();
            auto* ack=new DynamicObject;ack->setProperty("token",token);ack->setProperty("pid",int64(getpid()));ack->setProperty("ok",ok);
            TemporaryFile reply(folder.getChildFile("save.reply.json"));if(reply.getFile().replaceWithText(JSON::toString(var(ack))))reply.overwriteTargetFileWithTemporary();
        }
        const double next=requestedRate.load();if(next!=rate){std::lock_guard<std::mutex> guard(mutex);rate=next;for(auto& s:slots){s.plugin->releaseResources();s.plugin->setRateAndBufferSizeDetails(rate,maxFrames);s.plugin->prepareToPlay(rate,maxFrames);}}
        if(++ticks%4==0){
            const auto count=callbacks.load(std::memory_order_relaxed);
            stalledTicks=streaming&&count==lastCallbacks?stalledTicks+1:0;lastCallbacks=count;
            // If the audio thread hangs, stop claiming the rack is healthy even
            // when its GUI remains responsive. The controller restores dry audio.
            if(stalledTicks<5){
                pulse();
            }
        }
        // Some Windows editors synchronously service state requests on their
        // UI thread. Defer automatic snapshots until the original UI is hidden.
        const bool editorOpen=std::any_of(editors.begin(),editors.end(),[](const auto& e){return e->deferAutosave&&e->isVisible();});
        if(!editorOpen&&stateDirty.load()&&(editorWasOpen||ticks%40==0))save();
        editorWasOpen=editorOpen;
        if(ticks%40==0)publishLatency();
    }
};
class Window final : public DocumentWindow {
    Rack& owner;
public:Window(Rack& rack):DocumentWindow(rack.title+" - VST FX",rack_theme::colour(rack_theme::bg),DocumentWindow::closeButton|DocumentWindow::minimiseButton),owner(rack){setUsingNativeTitleBar(true);setColour(ResizableWindow::backgroundColourId,rack_theme::colour(rack_theme::bg));setContentNonOwned(&rack,true);centreWithSize(850,190);setResizable(true,false);visibilityChanged();}
void closeButtonPressed() override{setVisible(false);}
void visibilityChanged() override{owner.publishVisibility(isVisible());}
};
class App final : public JUCEApplication {
    std::unique_ptr<Rack> rack;std::unique_ptr<Window> window;
public:const String getApplicationName() override{return "Voicemixer Plugin Host";}const String getApplicationVersion() override{return "0.1";}
void initialise(const String& args) override{
    StringArray a;a.addTokens(args,true);a.trim();a.removeEmptyStrings();
    if(a.size()==2&&a[0]=="--probe"){
        AudioPluginFormatManager formats;formats.addDefaultFormats();OwnedArray<PluginDescription> found;
        for(int i=0;i<formats.getNumFormats();++i)formats.getFormat(i)->findAllTypesForFile(found,a[1].unquoted());
        Array<var> result;for(const auto* d:found)result.add(d->createXml()->toString());
        std::cout<<JSON::toString(var(result))<<std::endl;quit();return;
    }
    if(a.size()<3){std::cerr<<"Usage: linux-mixer-plugin-host <rack-folder> <node-name> <label> [--background]\n";setApplicationReturnValue(2);quit();return;}
    renderOnly=a.contains("--render-ui");
    rack=std::make_unique<Rack>(File(a[0].unquoted()),a[1].unquoted(),a[2].unquoted());
    rack->show=[this]{
        if(!window)window=std::make_unique<Window>(*rack);
        window->setVisible(true);window->toFront(true);
    };
    rack->hide=[this]{if(window)window->setVisible(false);};
    if(a.contains("--render-ui")){
        // The rack fills its ComboBox from a timer-driven load(), so let it
        // settle before capturing, then leave without creating a peer.
        const File out=a[a.indexOf("--render-ui")+1].unquoted();
        Timer::callAfterDelay(1200,[this,out]{std::cout<<(rack->captureTo(out)?"wrote ":"failed ")<<out.getFullPathName()<<std::endl;quit();});
        return;
    }
    // Background audio racks have no top-level native peer. Creating a peer
    // and immediately hiding it can leave a dead startup surface on XWayland.
    if(!a.contains("--background"))rack->show();
}
void shutdown() override{window.reset();rack.reset();}
};
}
START_JUCE_APPLICATION(App)
