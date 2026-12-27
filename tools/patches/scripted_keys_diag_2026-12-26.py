# 12-26: [diag] scripted keys: the file C:/Dev/kyty_keys.txt holds lines "<SDL key name> <hold ms>" (J 3000, Return 200,
# Up 100). The window loop takes the file (and removes it) and presses the keys one after the other through the host
# input, as the keyboard would - without the window having the focus. For test scripts: a synthetic key press needs the
# emulator in front and lands in whatever window IS in front.
import sys
root = 'C:/Dev/KytyPS5/src/'
rel = 'graphics/presentation/window/window.cpp'
data = open(root + rel, 'rb').read()
t = data.decode('utf-8'); crlf = '\r\n' in t; t = t.replace('\r\n', '\n')

def sub(old, new, count=1):
    global t
    if t.count(old) != count:
        print('MISMATCH', t.count(old), repr(old[:90])); sys.exit(1)
    t = t.replace(old, new)

sub('#include <cstdlib>\n#include <filesystem>\n', '#include <cstdlib>\n#include <deque>\n#include <filesystem>\n#include <fstream>\n')
sub('void WindowContext::Run() {\n\tCommon::Timer timer;\n',
    '// [diag] Scripted keys (test scripts): the file C:/Dev/kyty_keys.txt holds lines "<SDL key name> <hold ms>" (J 3000,\n'
    '// Return 200, Up 100). The window loop takes the file - and removes it, which tells the script the keys were taken -\n'
    '// and presses them one after the other through the host input, as the keyboard would. No window focus is needed,\n'
    '// and nothing is typed into another window.\n'
    'namespace {\n'
    'struct ScriptedKeys {\n'
    '\tstd::deque<std::pair<SDL_Keycode, uint64_t>> queue; // key, hold in ms\n'
    '\tSDL_Keycode held    = SDLK_UNKNOWN;\n'
    '\tuint64_t    until   = 0; // the held key is released then\n'
    '\tuint64_t    next_at = 0; // the next key is pressed no earlier\n'
    '\tuint64_t    checked = 0;\n'
    '};\n'
    '// True while a key is held or waits: the loop then wakes soon.\n'
    'bool ScriptedKeysStep(ScriptedKeys& keys, uint64_t now_ms) {\n'
    '\tif (keys.held != SDLK_UNKNOWN && now_ms >= keys.until) {\n'
    '\t\tHostInputKey(keys.held, false);\n'
    '\t\tkeys.held    = SDLK_UNKNOWN;\n'
    '\t\tkeys.next_at = now_ms + 150u;\n'
    '\t}\n'
    '\tif (keys.held == SDLK_UNKNOWN && !keys.queue.empty() && now_ms >= keys.next_at) {\n'
    '\t\tconst auto [key, hold] = keys.queue.front();\n'
    '\t\tkeys.queue.pop_front();\n'
    '\t\tHostInputKey(key, true);\n'
    '\t\tkeys.held  = key;\n'
    '\t\tkeys.until = now_ms + hold;\n'
    '\t}\n'
    '\tif (now_ms - keys.checked >= 200u) {\n'
    '\t\tkeys.checked = now_ms;\n'
    '\t\tconst char*     path = "C:/Dev/kyty_keys.txt";\n'
    '\t\tstd::error_code ec;\n'
    '\t\tif (std::filesystem::exists(path, ec)) {\n'
    '\t\t\t{\n'
    '\t\t\t\tstd::ifstream file(path);\n'
    '\t\t\t\tstd::string   name;\n'
    '\t\t\t\tuint64_t      hold = 0;\n'
    '\t\t\t\twhile (file >> name >> hold) {\n'
    '\t\t\t\t\tconst auto key = SDL_GetKeyFromName(name.c_str());\n'
    '\t\t\t\t\tstd::fprintf(stderr, "[input] scripted key %s for %llu ms%s\\n", name.c_str(), static_cast<unsigned long long>(hold),\n'
    '\t\t\t\t\t             key == SDLK_UNKNOWN ? " - UNKNOWN KEY NAME, skipped" : "");\n'
    '\t\t\t\t\tif (key != SDLK_UNKNOWN) keys.queue.emplace_back(key, std::min<uint64_t>(std::max<uint64_t>(hold, 20u), 60000u));\n'
    '\t\t\t\t}\n'
    '\t\t\t}\n'
    '\t\t\tstd::filesystem::remove(path, ec);\n'
    '\t\t}\n'
    '\t}\n'
    '\treturn keys.held != SDLK_UNKNOWN || !keys.queue.empty();\n'
    '}\n'
    '} // namespace\n'
    '\n'
    'void WindowContext::Run() {\n\tCommon::Timer timer;\n\tScriptedKeys  scripted_keys;\n')
sub('\t\tconst auto wait_ms = static_cast<int>(title_interval_ms - (now - title_time));\n',
    '\t\t// (Scripted keys: the file is looked for every 200 ms, a held key is released on time.)\n'
    '\t\tconst bool scripted = ScriptedKeysStep(scripted_keys, now);\n'
    '\t\tconst auto wait_ms  = std::min(static_cast<int>(title_interval_ms - (now - title_time)), scripted ? 20 : 200);\n')
if crlf: t = t.replace('\n', '\r\n')
open(root + rel, 'wb').write(t.encode('utf-8'))
print('ok')
