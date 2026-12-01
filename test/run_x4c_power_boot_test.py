#!/usr/bin/env python3
"""Run the production setup prefix with real SDK power-rail initialization."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root/'src/main.cpp').read_text(encoding='utf-8')
prefix = source[source.index('void setup() {'):source.index('  HalSystem::begin();')]
prefix = prefix.replace('setenv(', 'testSetenv(').replace('tzset()', 'testTzset()') + '}\n'
cpp = r'''
#include <cassert>
#include <BoardConfig.h>
namespace X4cWakeTrace { void captureEarly() {} }
bool held=true;
int mode=INPUT,level=LOW,steps=0,checkpoints=0;
void gpio_hold_dis(gpio_num_t pin){assert(pin==1 && steps++==0);held=false;}
void pinMode(int pin,int value){assert(pin==1 && !held && steps++==1);mode=value;}
void digitalWrite(int pin,int value){assert(pin==1 && !held && mode==OUTPUT && steps++==2);level=value;}
void checkRail(){
#if FREEINK_DEVICE_X4CLASSIC && !defined(SIMULATOR)
  assert(!held && mode==OUTPUT && level==HIGH && steps==3);
#else
  assert(held && mode==INPUT && level==LOW && steps==0);
#endif
  ++checkpoints;
}
void testSetenv(const char*,const char*,int){checkRail();}
void testTzset(){checkRail();}
void resetSpiPins(){checkRail();}
''' + prefix + r'''
int main(){
#if FREEINK_DEVICE_X4CLASSIC
  static_assert(BoardConfig::XTEINK_X4_CLASSIC.power.latch0==1);
  assert(!BoardConfig::latchConflictsWithBus(1));
#endif
  setup();assert(checkpoints==3);
  // A retained LOW hold must be released on the next boot as well.
  held=true;mode=INPUT;level=LOW;steps=checkpoints=0;
  setup();assert(checkpoints==3);
}
'''
hardware = root/'freeink-sdk/libs/hardware'
with tempfile.TemporaryDirectory(prefix='yomuka-classic-power-') as folder:
    out=Path(folder);(out/'test.cpp').write_text(cpp,encoding='utf-8')
    for classic,simulator in ((0,False),(1,False),(1,True)):
        exe=out/f'boot-{classic}-{simulator}'
        flags=['-DSIMULATOR'] if simulator else []
        subprocess.run([os.environ.get('CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                        f'-DFREEINK_DEVICE_X4CLASSIC={classic}',f'-DFREEINK_DEVICE_X4={1-classic}',
                        '-I'+str(hardware/'BoardConfig/include'),
                        '-I'+str(hardware/'XteinkDetect/test/host/stubs'),*flags,
                        str(out/'test.cpp'),'-o',str(exe)],check=True)
        subprocess.run([str(exe)],check=True)
print('PASS: Classic rail held before setup work, retained LOW released, C3/simulator untouched')
