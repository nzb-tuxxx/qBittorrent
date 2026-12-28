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

#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QTimer>

#include "headermap.h"

class QAbstractSocket;

namespace BitTorrent
{
    class Torrent;
}

namespace Http
{
    struct Request;

    class AsyncTorrentSender final : public QObject
    {
        Q_OBJECT
        Q_DISABLE_COPY_MOVE(AsyncTorrentSender)

    public:
        AsyncTorrentSender(BitTorrent::Torrent *torrent, int fileIndex, QAbstractSocket *socket, QObject *parent);
        ~AsyncTorrentSender() override;

        void run(const Request &request, HeaderMap headers);

    signals:
        void failed();
        void finished();

    private:
        void requestPiece();
        void receivePiece(int index, const QByteArray &data);
        void writeData();
        void sendError(int code, const QString &text);
        void releaseWindow();
        void complete(bool success);

        QPointer<BitTorrent::Torrent> m_torrent;
        const int m_fileIndex;
        QAbstractSocket *const m_socket;
        QTimer m_timer;
        QElapsedTimer m_elapsed;
        quint64 m_requestId = 0;
        qint64 m_waitStart = 0;
        qint64 m_bytesWritten = 0;
        HeaderMap m_headers;
        QByteArray m_head;
        QByteArray m_data;
        qint64 m_position = 0;
        qint64 m_end = 0;
        int m_pieceLength = 0;
        int m_windowSize = 0;
        int m_current = 0;
        int m_windowEnd = 0;
        bool m_started = false;
        bool m_done = false;
    };
}
