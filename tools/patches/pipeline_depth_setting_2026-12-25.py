# 12-25: how far the command processor runs ahead of the execution becomes a start-up setting (KYTY_PIPE_DEPTH):
# the operations queue, the resolved queues (a quarter of it) and the register snapshot rings. Default as before.
import sys
root = 'C:/Dev/KytyPS5/src/graphics/guest_gpu/'

def load(rel):
    data = open(root + rel, 'rb').read()
    return data.decode('utf-8').replace('\r\n', '\n'), b'\r\n' in data

def sub(text, rel, old, new, count=1):
    if text.count(old) != count:
        print('MISMATCH', rel, text.count(old), repr(old[:90])); sys.exit(1)
    return text.replace(old, new)

out = {}
rel = 'command_processor/gpuOperation.h'
t, crlf = load(rel)
t = sub(t, rel, 'enum class GpuOperationKind : uint8_t {\n',
        '// Staged pipeline: how many operations the command processor may be ahead of the execution (the operations\n'
        '// queue; the resolved queues hold a quarter of it, the register snapshot rings at least as many). Start-up:\n'
        '// KYTY_PIPE_DEPTH, a power of two from 256 (the default) to 65536. With two execution lanes a deep pipeline lets\n'
        '// the one command processor thread get past a long submission of one guest queue to the other queue\'s work.\n'
        '[[nodiscard]] size_t GpuPipelineDepth() noexcept;\n'
        '\n'
        'enum class GpuOperationKind : uint8_t {\n')
out[rel] = (t, crlf)

rel = 'command_processor/commandProcessor.h'
t, crlf = load(rel)
t = sub(t, rel, '\t\tstatic constexpr size_t Size = 512;\n',
        '\t\tstatic size_t Size() noexcept { return GpuPipelineDepth() > 512u ? GpuPipelineDepth() : 512u; }\n')
t = sub(t, rel, '\t\tsize_t                      current = Size;\n', '\t\tsize_t                      current = Size();\n')
out[rel] = (t, crlf)

rel = 'graphicsRun.h'
t, crlf = load(rel)
t = sub(t, rel, '\tCommon::SpscQueue<GpuOperation> m_operations {OperationQueueSize};\n',
        '\tCommon::SpscQueue<GpuOperation> m_operations {GpuPipelineDepth()};\n')
t = sub(t, rel, '\tCommon::SpscQueue<GpuOperation> m_resolved {ResolvedQueueSize};\n',
        '\tCommon::SpscQueue<GpuOperation> m_resolved {GpuPipelineDepth() / 4u};\n')
t = sub(t, rel, '\tCommon::SpscQueue<GpuOperation>      m_resolved1 {ResolvedQueueSize}; // lane 1\n',
        '\tCommon::SpscQueue<GpuOperation>      m_resolved1 {GpuPipelineDepth() / 4u}; // lane 1\n')
t = sub(t, rel, '\tstatic constexpr size_t OperationQueueSize   = 256;\n', '')
t = sub(t, rel, '\tstatic constexpr size_t         ResolvedQueueSize = 64;\n', '')
out[rel] = (t, crlf)

rel = 'graphicsRun.cpp'
t, crlf = load(rel)
t = sub(t, rel, 'SnapshotRing<T>::Size)', 'SnapshotRing<T>::Size())', 3)
t = sub(t, rel, '% SnapshotRing<T>::Size;', '% SnapshotRing<T>::Size();')
t = sub(t, rel,
        'GpuOperation CommandProcessor::MakeOperation(GpuOperationKind kind) {\n',
        'size_t GpuPipelineDepth() noexcept {\n'
        '\tstatic const size_t depth = [] {\n'
        '\t\tsize_t value = 256;\n'
        '\t\tif (const char* text = std::getenv("KYTY_PIPE_DEPTH"); text != nullptr) value = std::strtoull(text, nullptr, 10);\n'
        '\t\tvalue = std::bit_ceil(std::min<size_t>(std::max<size_t>(value, 256u), 65536u));\n'
        '\t\tif (value != 256u) std::fprintf(stderr, "[pipeline] depth %zu operations (KYTY_PIPE_DEPTH)\\n", value);\n'
        '\t\treturn value;\n'
        '\t}();\n'
        '\treturn depth;\n'
        '}\n'
        '\n'
        'GpuOperation CommandProcessor::MakeOperation(GpuOperationKind kind) {\n')
out[rel] = (t, crlf)
for rel, (text, crlf) in out.items():
    if crlf: text = text.replace('\n', '\r\n')
    open(root + rel, 'wb').write(text.encode('utf-8'))
print('ok')
