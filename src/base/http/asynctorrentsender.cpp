/*
 * Bittorrent Client using Qt and libtorrent.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 * In addition, as a special exception, the copyright holders give permission to
 * link this program with the OpenSSL project's "OpenSSL" library (or with
 * modified versions of it that use the same license as the "OpenSSL" library),
 * and distribute the linked executables. You must obey the GNU General Public
 * License in all respects for all of the code used other than "OpenSSL".  If you
 * modify file(s), you may extend this exception to your version of the file(s),
 * but you are not obligated to do so. If you do not wish to do so, delete this
 * exception statement from your version.
 */

#include "asynctorrentsender.h"

#include <algorithm>
#include <atomic>
#include <utility>
#include <variant>

#include <QAbstractSocket>
#include <QLoggingCategory>

#include "base/bittorrent/downloadpriority.h"
#include "base/bittorrent/torrent.h"
#include "base/bittorrent/torrentinfo.h"
#include "constants.h"
#include "rangerequest.h"
#include "request.h"
#include "response.h"
#include "responseserialization.h"

using namespace Qt::StringLiterals;

namespace
{
    Q_LOGGING_CATEGORY(streamLog, "qbittorrent.stream", QtWarningMsg)

    constexpr qint64 MAX_BUFFER_SIZE = 1024 * 1024;
    constexpr int WINDOW_BYTES = 4 * 1024 * 1024;
    constexpr int MAX_WINDOW_PIECES = 32;
    constexpr int DEADLINE_SPAN_MS = 720;
    constexpr int STALL_TIMEOUT = 60000;
}

Http::AsyncTorrentSender::AsyncTorrentSender(BitTorrent::Torrent *torrent, const int fileIndex
        , QAbstractSocket *socket, QObject *parent)
    : QObject(parent)
    , m_torrent {torrent}
    , m_fileIndex {fileIndex}
    , m_socket {socket}
{
    m_timer.setSingleShot(true);
    m_timer.setInterval(STALL_TIMEOUT);
    connect(&m_timer, &QTimer::timeout, this, [this] { sendError(504, u"Gateway Timeout"_s); });
    connect(socket, &QAbstractSocket::bytesWritten, this, &AsyncTorrentSender::writeData);
    connect(socket, &QAbstractSocket::disconnected, this, [this] { complete(false); });
    connect(torrent, &QObject::destroyed, this, [this] { complete(false); });
    connect(torrent, &BitTorrent::Torrent::streamInvalidated, this, [this] { sendError(409, u"Conflict"_s); });
    connect(torrent, &BitTorrent::Torrent::streamPieceReady, this, &AsyncTorrentSender::receivePiece);
}

Http::AsyncTorrentSender::~AsyncTorrentSender()
{
    releaseWindow();
}

void Http::AsyncTorrentSender::run(const Request &request, HeaderMap headers)
{
    m_headers = std::move(headers);
    m_headers.insert(HEADER_CACHE_CONTROL, u"no-store"_s);
    m_headers.insert(HEADER_ACCEPT_RANGES, u"bytes"_s);

    const auto info = m_torrent->info();
    const qint64 size = info.fileSize(m_fileIndex);
    qint64 start = 0;
    qint64 end = size;
    const bool partial = request.headers.contains(HEADER_RANGE);
    if (partial)
    {
        const auto range = parseRangeHeader(request.headers.value(HEADER_RANGE));
        if (!range)
        {
            sendError(400, u"Bad Request"_s);
            return;
        }

        if (const auto *bytes = std::get_if<Range>(&*range))
        {
            start = bytes->start;
            if ((bytes->end >= 0) && (bytes->end < size))
                end = bytes->end + 1;
        }
        else
        {
            start = size - std::min(size, std::get<qint64>(*range));
        }

        if (start >= end)
        {
            m_headers.insert(HEADER_CONTENT_RANGE, u"bytes */%1"_s.arg(size));
            sendError(416, u"Range Not Satisfiable"_s);
            return;
        }
        m_headers.insert(HEADER_CONTENT_RANGE, u"bytes %1-%2/%3"_s.arg(start).arg(end - 1).arg(size));
    }

    auto responseHeaders = m_headers;
    responseHeaders.insert(HEADER_CONTENT_TYPE, u"application/octet-stream"_s);
    responseHeaders.insert(HEADER_CONTENT_DISPOSITION, u"attachment"_s);
    responseHeaders.insert(HEADER_CONTENT_LENGTH, QString::number(end - start));
    const ResponseStatus status = partial ? ResponseStatus {206, u"Partial Content"_s} : ResponseStatus {200, u"OK"_s};
    m_head = serializeResponseHead(status, responseHeaders);
    if ((request.method == HEADER_REQUEST_METHOD_HEAD) || (start == end))
    {
        complete(m_socket->write(m_head) == m_head.size());
        return;
    }

    // Use torrent-relative offsets, including padding and shared boundary pieces.
    m_pieceLength = info.pieceLength();
    // Bound the number of outstanding deadlines for small pieces. For large
    // pieces, keep at least the next one in flight while sending the current one.
    m_windowSize = std::clamp(WINDOW_BYTES / m_pieceLength, 2, MAX_WINDOW_PIECES);
    m_position = info.fileOffset(m_fileIndex) + start;
    m_end = info.fileOffset(m_fileIndex) + end;
    m_current = static_cast<int>(m_position / m_pieceLength);
    m_windowEnd = m_current;
    if (streamLog().isInfoEnabled())
    {
        static std::atomic<quint64> nextId {0};
        m_requestId = ++nextId;
        m_elapsed.start();
        qCInfo(streamLog) << "begin" << m_requestId << "offset" << start << "length" << (end - start)
                          << "piece_size" << m_pieceLength << "window" << m_windowSize;
    }
    requestPiece();
}

void Http::AsyncTorrentSender::requestPiece()
{
    if (!m_torrent || m_torrent->isChecking()
        || (m_torrent->filePriorities().value(m_fileIndex) == BitTorrent::DownloadPriority::Ignored))
    {
        sendError(409, u"Conflict"_s);
        return;
    }

    if (m_elapsed.isValid())
        m_waitStart = m_elapsed.elapsed();

    if (m_current == m_windowEnd)
    {
        if (!m_torrent->acquireStreamPiece(m_current, 0))
        {
            sendError(409, u"Conflict"_s);
            return;
        }
        ++m_windowEnd;
    }

    // Submit the blocking read before speculative work, including on seeks.
    m_timer.start();
    m_torrent->readStreamPiece(m_current);

    // Keep the entire window inside libtorrent's one-second scheduling
    // horizon. Prefetch only schedules downloads, not reads into memory.
    while (((m_windowEnd - m_current) < m_windowSize)
        && ((static_cast<qint64>(m_windowEnd) * m_pieceLength) < m_end))
    {
        const int deadline = ((m_windowEnd - m_current) * DEADLINE_SPAN_MS) / m_windowSize;
        if (!m_torrent->acquireStreamPiece(m_windowEnd, deadline))
            break;
        ++m_windowEnd;
    }
}

void Http::AsyncTorrentSender::receivePiece(const int index, const QByteArray &data)
{
    if (m_done || (index != m_current) || !m_data.isEmpty())
        return;

    if (data.isEmpty())
    {
        sendError(502, u"Bad Gateway"_s);
        return;
    }

    if (m_elapsed.isValid())
    {
        const qint64 now = m_elapsed.elapsed();
        qCInfo(streamLog) << "ready" << m_requestId << "piece" << index
                          << "wait_ms" << (now - m_waitStart) << "elapsed_ms" << now
                          << "queued_bytes" << m_socket->bytesToWrite();
    }
    m_data = data;
    writeData();
}

void Http::AsyncTorrentSender::writeData()
{
    if (m_done || m_data.isEmpty())
        return;

    if (!m_started)
    {
        m_started = true;
        if (m_socket->write(m_head) != m_head.size())
        {
            complete(false);
            return;
        }
    }

    const qint64 capacity = MAX_BUFFER_SIZE - m_socket->bytesToWrite();
    if (capacity <= 0)
        return;

    const qint64 offset = m_position % m_pieceLength;
    const qint64 count = std::min({capacity, m_end - m_position, m_data.size() - offset});
    if ((count <= 0) || (m_socket->write(m_data.constData() + offset, count) != count))
    {
        complete(false);
        return;
    }

    if (m_elapsed.isValid() && (m_bytesWritten == 0))
        qCInfo(streamLog) << "first_write" << m_requestId << "elapsed_ms" << m_elapsed.elapsed();
    m_bytesWritten += count;
    m_position += count;
    m_timer.start();
    if (m_position == m_end)
    {
        complete(true);
        return;
    }
    if ((offset + count) == m_data.size())
    {
        m_data.clear();
        m_torrent->releaseStreamPiece(m_current);
        ++m_current;
        requestPiece();
    }
}

void Http::AsyncTorrentSender::sendError(const int code, const QString &text)
{
    if (m_done)
        return;
    if (m_elapsed.isValid())
        qCInfo(streamLog) << "error" << m_requestId << "code" << code << "piece" << m_current;

    // Once a response is in flight, a second HTTP status would corrupt the media.
    if (m_started)
    {
        complete(false);
        return;
    }

    if (code != 416)
        m_headers.remove(HEADER_CONTENT_RANGE);
    m_headers.insert(HEADER_CONTENT_LENGTH, u"0"_s);
    const QByteArray head = serializeResponseHead({code, text}, m_headers);
    complete(m_socket->write(head) == head.size());
}

void Http::AsyncTorrentSender::releaseWindow()
{
    while (m_torrent && (m_current < m_windowEnd))
    {
        m_torrent->releaseStreamPiece(m_current);
        ++m_current;
    }
}

void Http::AsyncTorrentSender::complete(const bool success)
{
    if (m_done)
        return;

    m_done = true;
    m_timer.stop();
    if (m_elapsed.isValid())
    {
        qCInfo(streamLog) << "end" << m_requestId << "elapsed_ms" << m_elapsed.elapsed()
                          << "bytes_written" << m_bytesWritten << "complete" << (success && (m_position == m_end));
    }
    releaseWindow();
    deleteLater();
    if (success)
        emit finished();
    else
        emit failed();
}
