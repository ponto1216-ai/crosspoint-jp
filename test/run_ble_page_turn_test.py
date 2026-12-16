#!/usr/bin/env python3
"""Exercise the Yomuka reader adapters with the real upstream HID defaults."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
reader = root / "src/activities/reader"
main = (root / "src/main.cpp").read_text(encoding="utf-8")
deliver = main[main.index("static bool deliver(bleturner::Action"):main.index("static void begin() {", main.index("static bool deliver(bleturner::Action"))]


def adapter(book):
    source = (reader / (book + "ReaderActivity.cpp")).read_text(encoding="utf-8")
    start = source.index("  if (PageRemote::turn &&")
    return source[start:source.index("  if (!prevTriggered && !nextTriggered)", start)]


xtc = (reader / "XtcReaderActivity.cpp").read_text(encoding="utf-8")
xtc_keys = xtc[xtc.index("  const bool usePressForPageTurn"):xtc.index("  if (!prevTriggered && !nextTriggered)")]
source = r"""
#include <cassert>
#define FREEINK_CAP_BLE_HID_HOST 1
#include "PageRemote.h"
struct {bool active=true; bool acceptsRemotePages() const {return active;}} activityManager;
struct RenderLock {static inline bool busy=false; static bool peek(){return busy;}};
namespace PageRemote {
bool writable=true;
int saves=0;
bool save(){++saves;return writable;}
""" + deliver + r"""
}
int epub(bool verticalMode, bool prevTriggered=false, bool nextTriggered=false){
""" + adapter("Epub") + r"""
  if(prevTriggered) return verticalMode ? 1 : -1;
  if(nextTriggered) return verticalMode ? -1 : 1;
  return 0;
}
int txt(){
  bool prevTriggered=false, nextTriggered=false;
""" + adapter("Txt") + r"""
  return nextTriggered - prevTriggered;
}
struct CrossPointSettings {enum SHORT_PWRBTN {PAGE_TURN};};
struct {bool longPressChapterSkip=false, tiltPageTurn=false; int shortPwrBtn=0;} SETTINGS;
struct {bool wasTiltedForward(){return false;} bool wasTiltedBack(){return false;}} halTiltSensor;
struct MappedInputManager {
  enum class Button {PageBack,Left,Power,PageForward,Right};
  bool wasPressed(Button){return false;}
  bool wasReleased(Button){return false;}
} mappedInput;
int xtc(){
""" + xtc_keys + r"""
  return prevTriggered - nextTriggered;
}
int main(){
  using namespace PageRemote;
  using namespace bleturner;
  assert(!showReaderToggle());
  toggleFromReader();
  assert(!config.enabled && !saves);
  strcpy(config.peerAddr,"AA:BB:CC:DD:EE:FF");
  config.remoteCount=1;
  assert(showReaderToggle());
  toggleFromReader();
  assert(config.enabled && saves==1);
  writable=false;
  toggleFromReader();
  assert(config.enabled && saves==2);
  writable=true;
  toggleFromReader();
  assert(!config.enabled && saves==3 && config.remoteCount==1);
  assert(!strcmp(config.peerAddr,"AA:BB:CC:DD:EE:FF"));
  assert(!deliver(Action::NextPage));
  painted=true;
  RenderLock::busy=true;
  assert(!deliver(Action::NextPage));
  RenderLock::busy=false;
  activityManager.active=false;
  assert(!deliver(Action::NextPage));
  activityManager.active=true;
  assert(!deliver(Action::ReaderMenu));
  assert(!deliver(pageActionFor(config,kUsageRight,0)));
  assert(!epub(true) && !epub(false) && !txt() && !xtc());
  config.enabled=1;
  for(int dir : {-1,1}){
    turn=0;
    assert(deliver(pageActionFor(config,dir>0 ? kUsagePageDown : kUsagePageUp,0)));
    assert(!deliver(Action::NextPage));
    assert(epub(true)==dir && epub(false)==dir && txt()==dir && xtc()==dir);
    assert(epub(false,true,false)==-1);
  }
}
"""
with tempfile.TemporaryDirectory() as temp:
    cpp = Path(temp) / "turn.cpp"
    exe = Path(temp) / "turn"
    cpp.write_text(source, encoding="utf-8")
    includes = ["-I" + str(root / p) for p in ("src", "lib/BlePageTurner/include", "lib/BleKeyboardHost/include")]
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", *includes, str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: saved peer toggle, write failure, page input gating, one command per pass, EPUB vertical/horizontal, TXT and XTC")
