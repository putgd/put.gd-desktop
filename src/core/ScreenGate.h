#pragma once
#include <functional>
#include <memory>
#include <utility>
namespace putgd {
// #4497: put.gd's own recording frame, dimming and controls are on the screen while it takes a screenshot during a
// recording. They are emptied for the moment the screen is read.
class ScreenGate {
public:
 // needed: whether anything of ours is up now. clear: empties it and then runs its argument, soon in any case.
 // hold: starts one clear, before clear runs; what it returns ends that one.
 struct Clearing {std::function<bool()> needed;std::function<void(std::function<void()>)> clear;std::function<std::function<void()>()> hold;};
 void setScreenClearing(Clearing clearing) {clearing_=std::move(clearing);}
 bool screenNeedsClearing() const {return clearing_.needed&&clearing_.needed();}
 // Runs read once the screen is clear, at once without a recording. The screen stays clear until the last copy of the
 // token is gone, so a refused, failed or cancelled read brings everything back too.
 using ClearScreen=std::shared_ptr<void>;
 void clearScreen(std::function<void(ClearScreen)> read) {
  if(!screenNeedsClearing()){read({});return;}
  ClearScreen held(static_cast<void*>(this),[restore=clearing_.hold()](void*){restore();});
  clearing_.clear([held=std::move(held),read=std::move(read)]()mutable{read(std::move(held));});
 }
private:
 Clearing clearing_;
};
}
