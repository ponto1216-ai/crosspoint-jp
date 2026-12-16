#!/usr/bin/env python3
"""Check the production render waiter uses one initialized mux and wakes its caller.

Deterministic handoff harness; not a FreeRTOS SMP timing simulation.
"""
import os
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'src/activities/ActivityManager.cpp').read_text(encoding='utf-8')
header = (root / 'src/activities/ActivityManager.h').read_text(encoding='utf-8')
render = source[source.index('void ActivityManager::renderTaskLoop()'):source.index('void ActivityManager::loop()')]
wait = source[source.index('void ActivityManager::requestUpdateAndWait()'):source.index('// RenderLock')]
mux = re.search(r'portMUX_TYPE waitingTaskMux\s*=\s*[^;]+;', header).group(0)
cpp = r'''
#include <cassert>
#include <utility>
using TaskHandle_t=int;
constexpr int pdTRUE=1,portMAX_DELAY=999,eIncrement=1;
struct portMUX_TYPE {int magic; bool held;};
#define portMUX_INITIALIZER_UNLOCKED {0x51,false}
portMUX_TYPE* expectedMux=nullptr;
int enters=0, exits=0, currentTask=1, renderPending=0, wakePending=0, renders=0;
void taskENTER_CRITICAL(portMUX_TYPE* mux){
  assert(mux && mux==expectedMux && mux->magic==0x51 && !mux->held);
  mux->held=true;++enters;
}
void taskEXIT_CRITICAL(portMUX_TYPE* mux){
  assert(mux && mux==expectedMux && mux->held);mux->held=false;++exits;
}
namespace PageRemote {bool painted=false;}
struct RenderLock {bool ownsLock() const {return true;} ~RenderLock(){}};
struct HalPowerManager {struct Lock {~Lock(){}};};
struct Activity {bool acceptsRemotePages() const {return true;} void render(RenderLock&&){++renders;}};
struct ActivityManager {
  TaskHandle_t waitingTaskHandle=0,renderTaskHandle=2;
  int renderingMutex=3;
  Activity* currentActivity=nullptr;
  MUX_DECL
  void renderTaskLoop();void requestUpdateAndWait();
};
ActivityManager* manager=nullptr;
struct RenderFinished {};
int xTaskGetCurrentTaskHandle(){return currentTask;}
int xSemaphoreGetMutexHolder(int){return 0;}
void xTaskNotify(int target,int count,int mode){
  assert(!expectedMux->held && count==1 && mode==eIncrement);
  if(target==2){assert(currentTask==1);++renderPending;}
  else {assert(target==1 && currentTask==2);++wakePending;}
}
void ulTaskNotifyTake(int clear,int ticks){
  assert(clear==pdTRUE && ticks==portMAX_DELAY && !expectedMux->held);
  if(currentTask==2){if(!renderPending)throw RenderFinished{};--renderPending;return;}
  assert(currentTask==1 && manager->waitingTaskHandle==1);
  currentTask=2;
  try{manager->renderTaskLoop();}catch(RenderFinished&){}
  currentTask=1;
  assert(wakePending==1);--wakePending;
}
'''.replace('MUX_DECL', mux) + (render + wait).replace('nullptr', '0') + r'''
int main(){
  ActivityManager instance;manager=&instance;expectedMux=&instance.waitingTaskMux;
  instance.renderTaskHandle=0;instance.requestUpdateAndWait();assert(enters==0);
  instance.renderTaskHandle=2;
  instance.requestUpdateAndWait(); // no activity still wakes the caller
  assert(instance.waitingTaskHandle==0 && enters==2 && exits==2 && renders==0);
  Activity activity;instance.currentActivity=&activity;
  for(int i=0;i<3;++i)instance.requestUpdateAndWait();
  assert(PageRemote::painted);
  assert(renders==3 && enters==8 && exits==8 && !expectedMux->held);
  assert(instance.waitingTaskHandle==0 && renderPending==0 && wakePending==0);
}
'''
with tempfile.TemporaryDirectory(prefix='yomuka-render-waiter-') as directory:
    out = Path(directory)
    (out/'test.cpp').write_text(cpp,encoding='utf-8')
    subprocess.run([os.environ.get('CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                    str(out/'test.cpp'),'-o',str(out/'test')],check=True)
    subprocess.run([str(out/'test')],check=True,timeout=10)
print('PASS: initialized shared mux, no-task/no-activity paths, repeated render completion')
