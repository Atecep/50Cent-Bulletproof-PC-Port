#include "sdk/linux/runtime/app/app.h"
#include "src/game/native_menu_state.h"
#include "src/game/native_audio_settings.h"
#include <sstream>
#include "src/game/typography.h"
#include <array>
#include <map>
#include <string>
#include <cstdlib>
#include <iostream>
static void Check(bool yes,const char* why){if(!yes){std::cerr<<why<<'\n';std::exit(1);}}
static void CheckAudioSettings() {
    using namespace native_audio;
    std::array<uint8_t, 0x34> profile{};
    profile.fill(0x55);
    const auto set = [&](Levels levels) {
        std::memcpy(profile.data() + 0x15, levels.enabled.data(), 3);
        std::memcpy(profile.data() + 0x18, levels.volume.data(), 12);
    };
    const Levels defaults{{95, 85, 95}, {1, 1, 1}};
    const Levels custom{{68, 82, 93}, {1, 1, 0}};
    Load({});
    set(custom);
    const auto original = profile;
    Check(!Sync(profile.data(), 0, 0x27C78, 0) && profile == original, "legacy profile preserved");
    Check(!Sync(profile.data(), 3, 0x5B2C6, 0x4200) && !saved, "opening Audio is not an edit");
    Check(Sync(profile.data(), 3, 0x5B3D6, 0x4010), "capture mute and previous slider level");
    toml::table table;
    Save(table);
    std::ostringstream text;
    text << table;
    Load(toml::parse(text.str()));
    Check(saved == custom, "audio TOML round trip");
    for (auto caller : {0x25A94, 0x27C78}) {
        set(defaults);
        Check(!Sync(profile.data(), 0, caller, 0) && profile == original,
              "restore before startup and profile mixer apply");
    }
    set(defaults);
    Check(Sync(profile.data(), 3, 0x25A94, 0) && saved == defaults, "native Default");
    Save(table);
    Load(table);
    Check(saved == defaults, "Default survives restart");
    table["native_audio"]["music"].as_table()->insert_or_assign("volume", 101);
    Load(table);
    Check(!saved, "invalid preferences leave guest profile in charge");
}

int main(){
 CheckAudioSettings();
 {
    std::array<uint8_t, 0x48> header{};
    const auto set = [&](size_t offset, uint32_t value) {
        std::memcpy(header.data() + offset, &value, sizeof(value));
    };
    set(0x40, typography::IndexOffset);
    set(0x44, 0x80);
    set(0x30, 256 | (128 << 16));
    const auto matches = [&](const char* name) {
        std::memcpy(header.data(), name, std::strlen(name) + 1);
        return typography::FontAtlas(header.data(), 256, 128);
    };
    Check(matches("XTF_0000menu_small") && matches("XTF_0000hudfont") && matches("XTF_0000subwayfont"),
          "native font pages");
    Check(!matches("XTF_0000buttons_Xbox") && !matches("XTF_0000icons") &&
          !matches("XTF_0000menu_small_extra"), "reject sprites and name prefixes");
    Check(!matches("XTF_0000pressStart"), "reject wrong atlas shape");
    set(0x30, 128 | (256 << 16));
    Check(typography::FontAtlas(header.data(),128,256), "title font");
    set(0x40, 0);
    Check(!typography::FontAtlas(header.data(),128,256), "reject unrelated backing data");
 }
 for (auto mode : {app::Mode{2560,1080}, app::Mode{3440,1440}, app::Mode{5120,2160}}) {
  const auto wide = app::ResolutionForAspect(mode, "16:9");
  const auto classic = app::ResolutionForAspect(mode, "4:3");
  Check(wide.width == mode.height * 16 / 9 && classic.width == mode.height * 4 / 3, "Switch from ultrawide");
  Check(app::ResolutionForAspect(wide, "21:9").width == mode.width &&
        app::ResolutionForAspect(classic, "21:9").width == mode.width, "Exact ultrawide preset");
 }
 Check(app::ResolutionForAspect({0,0}, "21:9").width == 0, "Keep Auto");
 Check(app::ResolutionForAspect({1280,720}, "21:9").height == 1080, "First ultrawide level");
 Check(app::ResolutionForAspect({1600,1080}, "21:9").width == 1600, "Keep custom size");
 const char* mainLabels[] = {"New Game", "Load Game", "Options", "Exit Game"};
 for (int row = 0; row < 4; ++row) {
  Check(std::string(native_menu::MainMenuLabel(row)) == mainLabels[row], "Main menu order");
 }
 Check(native_menu::ExitGameRow == 3 && !native_menu::MainMenuLabel(4), "Exit Game is last");
 using native_menu::ExitDialogAction;
 using native_menu::ExitDialogInput;
 Check(ExitDialogInput(0, true, true, false) == ExitDialogAction::Move, "moving to Yes cannot also quit");
 Check(ExitDialogInput(1, true, true, false) == ExitDialogAction::Move, "moving off Yes cannot quit");
 Check(ExitDialogInput(0, false, true, false) == ExitDialogAction::Back, "confirm No closes the dialog");
 Check(ExitDialogInput(1, false, true, false) == ExitDialogAction::Quit, "confirm displayed Yes quits");
 Check(ExitDialogInput(1, true, true, true) == ExitDialogAction::Back, "cancel takes priority");

 for (const bool pause : {false, true}) {
  const auto origCount = native_menu::OptionsOriginalCount(pause);
  Check(origCount == (pause ? 6 : 5), "Original scene widget count");
  const int count = origCount + 2;
  const char* labels[] = {"Controller", "Keyboard & Mouse", "Camera", "Audio",
                          "PC Port Settings", "Customize Pager", pause ? "Codes" : "Credits", "Autosave"};
  for (int row = 0; row < count; ++row) {
   Check(std::string(native_menu::OptionsLabel(pause, row)) == labels[row], "Options order");
   if (row != native_menu::OptionsKeyboardRow && row != native_menu::OptionsPcPortRow) {
    const int expectedWidget = row > native_menu::OptionsPcPortRow ? row - 2
                             : row > native_menu::OptionsKeyboardRow ? row - 1 : row;
    Check(native_menu::OptionsWidgetRow(row) == expectedWidget,
          "Original Options entry keeps its original activation widget");
   }
  }
  constexpr uint32_t confirmAndBack = 0x30;
  Check(native_menu::OptionsWidgetRow(native_menu::OptionsPcPortRow) ==
        native_menu::OptionsWidgetRow(native_menu::OptionsPcPortRow + 1),
        "PC settings and relocated Pager share the native highlight widget");
  Check(native_menu::OptionsNativeWidgetActions(native_menu::OptionsPcPortRow, confirmAndBack) == 0x20 &&
        native_menu::OptionsNativeWidgetActions(native_menu::OptionsKeyboardRow, confirmAndBack) == 0x20,
        "host rows own confirmation, even when the guest has a cached confirm edge");
  Check(native_menu::OptionsNativeWidgetActions(native_menu::OptionsPcPortRow + 1, confirmAndBack) == confirmAndBack,
        "relocated Pager retains its native actions");
  Check(native_menu::OptionsLabel(pause, count) == nullptr, "Options bounds");
 }

 std::map<uint32_t,uint32_t> ram;
 std::map<uint32_t,uint8_t> bytes;
 auto read=[&](uint32_t a){return ram[a];};auto byte=[&](uint32_t a){return bytes[a];};
 ram[0x323050]=0xA000;
 ram[0x329A10]=2;
 Check(native_menu::CanResumeWithCancel(native_menu::PauseMenuDescriptor, read), "Escape resumes from the active pause root");
 Check(!native_menu::CanResumeWithCancel(native_menu::PdaMusicList, read), "Escape stays Back in PDA submenus");
 ram[0xA30C]=1;
 Check(!native_menu::CanResumeWithCancel(native_menu::PauseMenuDescriptor, read), "Native dialogs own Escape above the root");
 ram[0xA30C]=0;
 ram[0x3344F5]=1;
 Check(!native_menu::CanResumeWithCancel(native_menu::PauseMenuDescriptor, read), "Native notices own Escape above the root");
 ram[0x3344F5]=0;
 Check(!native_menu::Descriptor(read),"no menu before stack initialization");
 ram[0x32A170]=0x9000; // unrelated SceneManager pointer
 ram[0x32A17C]=2;ram[0x32A184]=0x1000;ram[0x1000]=0x2000;ram[0x1004]=0x3000;
 ram[0x200C]=0x3335A0;ram[0x300C]=0x332B14;
 Check(native_menu::Controller(read)==0x3000 && native_menu::Descriptor(read)==0x332B14,
       "active descriptor follows top controller, not depth or SceneManager");
 ram[0x3004]=0x7000;ram[0x3008]=0x4000;ram[0x4028]=0x5000;ram[0x4030]=4;
 for(unsigned i=0;i<4;++i){
  auto name=std::string("ROW")+char('0'+i);unsigned va=0x6000+i*16;
  for(unsigned j=0;j<name.size();++j)bytes[va+j]=name[j];
  ram[0x332B14+0x28+i*4]=va;ram[0x5000+i*8]=0x7000+i*256;
  ram[0x5004+i*8]=native_menu::NameHash(va,byte);
 }
 Check(native_menu::SelectedSlot(read,byte)==0,"slot0 follows native selected widget");
 ram[0x3004]=0x7300;Check(native_menu::SelectedSlot(read,byte)==3,"slot3 follows native selected widget");
 ram[0x300C]=0x3329AC;ram[0x3004]=0x7400;ram[0x3329AC+0x28+4*4]=0x6040;
 for(unsigned j=0;j<5;++j)bytes[0x6040+j]="ROW4"[j];
 ram[0x5000+4*8]=0x7400;ram[0x5004+4*8]=native_menu::NameHash(0x6040,byte);ram[0x4030]=5;
 Check(native_menu::SelectedSlot(read,byte)==4,"slot4 follows 5th widget in Controls descriptor 0x3329AC");
 ram[0x300C]=0x332BC8;ram[0x3004]=0x7200;ram[0x332BC8+0x28+2*4]=0x6020;
 for(unsigned j=0;j<5;++j)bytes[0x6020+j]="ROW2"[j];
 ram[0x5000+2*8]=0x7200;ram[0x5004+2*8]=native_menu::NameHash(0x6020,byte);ram[0x4030]=3;
 Check(native_menu::SelectedSlot(read,byte)==2,"slot2 follows 3rd widget in original Pager descriptor 0x332BC8");
 ram[0x300C]=0x332B14;ram[0x3004]=0x7300;
 ram[0x32A17C]=1;Check(native_menu::Descriptor(read)==0x3335A0,"pop resumes parent menu");
 native_menu::ActionReleaseGuard guard;
 Check(!guard.Block(false,true),"ordinary B reaches the native menu");
 guard.Arm();
 for(int i=0;i<20;++i)Check(guard.Block(false,true),"held revert B cannot pop the underlying menu");
 Check(guard.Block(false,false),"release terminates the confirmation press");
 Check(!guard.Block(false,true),"a later independent B works normally");
 guard.Arm();Check(guard.Block(true,false),"held keep A cannot activate a native widget");
 std::cout<<"PASS: real menu stack, named widgets, native selected rows and parent restoration\n";
}
