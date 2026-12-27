# 12-26 (user: "Make the lanes switch the default once the soak is clean"): the lane set is ON by default. Off: KYTY_LANES=0
# or the file C:/Dev/kyty_lanes_off (start-up). It needs the recording thread, the pipeline and the resolve thread, and
# does not go with the old thread split by guest queue or the shared async queue.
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
t = sub(t, rel,
        '// The lane set as one start-up switch (KYTY_LANES=1 or the file C:/Dev/kyty_lanes_on): two execution lanes, a command\n'
        '// stream each with reserved ticks, pipeline depth 8192, free order, and the renderer handed over during download waits.\n',
        '// The lane set, ON BY DEFAULT (off at start-up: KYTY_LANES=0 or the file C:/Dev/kyty_lanes_off): two execution lanes, a\n'
        '// command stream each with reserved ticks, pipeline depth 8192, free order, and the renderer handed over during download\n'
        '// waits. Only where the recording thread, the pipeline and the resolve thread are on.\n')
out[rel] = (t, crlf)

rel = 'graphics/guest_gpu/graphicsRun.cpp'
t, crlf = load(rel)
t = sub(t, rel,
        'bool GpuLanesPreset() {\n'
        '\tstatic const bool on = [] {\n'
        '\t\tconst char*     value = std::getenv("KYTY_LANES");\n'
        '\t\tstd::error_code ec;\n'
        '\t\treturn value != nullptr ? value[0] == \'1\' : std::filesystem::exists("C:/Dev/kyty_lanes_on", ec);\n'
        '\t}();\n'
        '\treturn on;\n'
        '}\n',
        'bool GpuLanesPreset() {\n'
        '\tstatic const bool on = [] {\n'
        '\t\t// On by default (user, 2026-12-26; the old file C:/Dev/kyty_lanes_on is not needed any more). It stands on the\n'
        '\t\t// recording thread, the pipeline and the resolve thread, and does not go with the old thread split by guest\n'
        '\t\t// queue or the shared async queue (which turn those off).\n'
        '\t\tif (!StageOn("C:/Dev/kyty_lanes_off", "KYTY_LANES")) return false;\n'
        '\t\tstd::error_code ec;\n'
        '\t\treturn StageOn("C:/Dev/kyty_recordthread_off", "KYTY_RECORD_THREAD") && StageOn("C:/Dev/kyty_pipeline_off", "KYTY_PIPELINE") &&\n'
        '\t\t       StageOn("C:/Dev/kyty_resolve_off", "KYTY_RESOLVE") && !std::filesystem::exists("C:/Dev/kyty_threadsplit_on", ec) &&\n'
        '\t\t       !std::filesystem::exists("C:/Dev/kyty_asyncqueue_on", ec);\n'
        '\t}();\n'
        '\treturn on;\n'
        '}\n')
t = sub(t, rel,
        '\t\t\t\t\tstd::fprintf(stderr, "[exec2] LANES preset (KYTY_LANES / C:/Dev/kyty_lanes_on): two lanes, two command streams with "\n'
        '\t\t\t\t\t                     "reserved ticks, pipeline depth 8192, free order, renderer handed over during download waits "\n'
        '\t\t\t\t\t                     "(off at run time: C:/Dev/kyty_lanes_handover_off)\\n");\n',
        '\t\t\t\t\tstd::fprintf(stderr, "[exec2] LANES ON (default; off: KYTY_LANES=0 or C:/Dev/kyty_lanes_off): two lanes, two command "\n'
        '\t\t\t\t\t                     "streams with reserved ticks, pipeline depth 8192, free order, renderer handed over during "\n'
        '\t\t\t\t\t                     "download waits (that part off at run time: C:/Dev/kyty_lanes_handover_off)\\n");\n')
out[rel] = (t, crlf)

for rel, (text, crlf) in out.items():
    if crlf: text = text.replace('\n', '\r\n')
    open(root + rel, 'wb').write(text.encode('utf-8'))
print('ok')
