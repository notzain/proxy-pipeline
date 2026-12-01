#include "log/ILogSink.hpp"
#include "SpdlogUtils.hpp"
#include "log/Structured.hpp"

namespace Proxy::Log {

void ILogSink::logStructured(const StructuredLogRecord& record)
{
    fmt::memory_buffer buf;
    Detail::formatStructuredText(buf, record, m_formatOptions);
    log(record.level, std::string_view(buf.data(), buf.size()));
}

void ILogSink::setFormatOptions(const LogFormatOptions& options)
{
    m_formatOptions = options;
}

LogFormatOptions ILogSink::getFormatOptions() const
{
    return m_formatOptions;
}

} // namespace Proxy::Log
