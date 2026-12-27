# 12-26: ONE start-up switch for the lane set that gains in gameplay: KYTY_LANES=1 (or the file C:/Dev/kyty_lanes_on) =
# two execution lanes + a command stream each with reserved ticks + pipeline depth 8192 + free order + the hand-over of
# the renderer during download waits (pause, pause_dl, pause_walk). Run-time off of the hand-over part:
# C:/Dev/kyty_lanes_handover_off.
import sys
root = 'C:/Dev/KytyPS5/src/'

def load(rel):
    data = open(root + rel, 'rb').read()
    return data.decode('utf-8').replace('\r\n', '\n'), b'\r\n' in data

def sub(text, rel, old, new, count=1):
    if text.count(old) != count:
        print('MISMATCH', rel, text.count(old), repr(old[:90])); sys.exit(1)
    return text.replace(old, new)

out = {}

rel = 'graphics/host_gpu/renderer/render.h'
t, crlf = load(rel)
t = sub(t, rel, '// Two execution lanes with a command stream each (KYTY_EXEC2 + KYTY_EXEC2_STREAMS).\n',
        '// The lane set as one start-up switch (KYTY_LANES=1 or the file C:/Dev/kyty_lanes_on): two execution lanes, a command\n'
        '// stream each with reserved ticks, pipeline depth 8192, free order, and the renderer handed over during download waits.\n'
        '[[nodiscard]] bool GpuLanesPreset();\n'
        '// Its hand-over part (run-time off: the file C:/Dev/kyty_lanes_handover_off). Call with the renderer.\n'
        '[[nodiscard]] bool GpuLanesHandOver();\n'
        '// Two execution lanes with a command stream each (KYTY_EXEC2 + KYTY_EXEC2_STREAMS).\n')
out[rel] = (t, crlf)

rel = 'graphics/guest_gpu/graphicsRun.cpp'
t, crlf = load(rel)
t = sub(t, rel,
        'bool GpuExecStreams() {\n',
        'bool GpuLanesPreset() {\n'
        '\tstatic const bool on = [] {\n'
        '\t\tconst char*     value = std::getenv("KYTY_LANES");\n'
        '\t\tstd::error_code ec;\n'
        '\t\treturn value != nullptr ? value[0] == \'1\' : std::filesystem::exists("C:/Dev/kyty_lanes_on", ec);\n'
        '\t}();\n'
        '\treturn on;\n'
        '}\n'
        '\n'
        'bool GpuLanesHandOver() {\n'
        '\tif (!GpuLanesPreset()) return false;\n'
        '\tstatic int64_t checked = 0; // read and written with the renderer\n'
        '\tstatic bool    on      = true;\n'
        '\tif (const auto now = Common::CoarseNowNs(); now - checked > 2\'000\'000\'000ll) {\n'
        '\t\tchecked = now;\n'
        '\t\tstd::error_code ec;\n'
        '\t\ton = !std::filesystem::exists("C:/Dev/kyty_lanes_handover_off", ec);\n'
        '\t}\n'
        '\treturn on;\n'
        '}\n'
        '\n'
        'bool GpuExecStreams() {\n')
t = sub(t, rel,
        '\t\tif (const char* text = std::getenv("KYTY_PIPE_DEPTH"); text != nullptr) value = std::strtoull(text, nullptr, 10);\n',
        '\t\tif (GpuLanesPreset()) value = 8192; // (both lanes are to have work at once)\n'
        '\t\tif (const char* text = std::getenv("KYTY_PIPE_DEPTH"); text != nullptr) value = std::strtoull(text, nullptr, 10);\n')
t = sub(t, rel,
        '\t\t\t\tif (const char* value = std::getenv("KYTY_EXEC2"); value != nullptr && value[0] == \'1\') m_exec2 = true;\n',
        '\t\t\t\tif (const char* value = std::getenv("KYTY_EXEC2"); value != nullptr && value[0] == \'1\') m_exec2 = true;\n'
        '\t\t\t\tif (GpuLanesPreset()) {\n'
        '\t\t\t\t\tm_exec2 = true;\n'
        '\t\t\t\t\tstd::fprintf(stderr, "[exec2] LANES preset (KYTY_LANES / C:/Dev/kyty_lanes_on): two lanes, two command streams with "\n'
        '\t\t\t\t\t                     "reserved ticks, pipeline depth 8192, free order, renderer handed over during download waits "\n'
        '\t\t\t\t\t                     "(off at run time: C:/Dev/kyty_lanes_handover_off)\\n");\n'
        '\t\t\t\t}\n')
t = sub(t, rel,
        '\t\t\t\t\tint streams = std::filesystem::exists("C:/Dev/kyty_exec2streams_on") ? 2 : 0;\n',
        '\t\t\t\t\tint streams = std::filesystem::exists("C:/Dev/kyty_exec2streams_on") || GpuLanesPreset() ? 2 : 0;\n')
t = sub(t, rel,
        '\t\ton      = std::filesystem::exists("C:/Dev/kyty_exec2free_on");\n',
        '\t\ton      = GpuLanesPreset() || std::filesystem::exists("C:/Dev/kyty_exec2free_on");\n')
t = sub(t, rel,
        '\t\ton      = std::filesystem::exists("C:/Dev/kyty_threadsplit_pause");\n',
        '\t\ton      = GpuLanesHandOver() || std::filesystem::exists("C:/Dev/kyty_threadsplit_pause");\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/cache/bufferCache.cpp'
t, crlf = load(rel)
t = sub(t, rel,
        '\t\ton      = std::filesystem::exists("C:/Dev/kyty_threadsplit_pause_walk");\n',
        '\t\ton      = GpuLanesHandOver() || std::filesystem::exists("C:/Dev/kyty_threadsplit_pause_walk");\n')
t = sub(t, rel,
        '\t\ton      = std::filesystem::exists("C:/Dev/kyty_threadsplit_pause_dl");\n',
        '\t\ton      = GpuLanesHandOver() || std::filesystem::exists("C:/Dev/kyty_threadsplit_pause_dl");\n')
out[rel] = (t, crlf)

for rel, (text, crlf) in out.items():
    if crlf: text = text.replace('\n', '\r\n')
    open(root + rel, 'wb').write(text.encode('utf-8'))
print('ok')
