// Copyright (C) 2024 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR GPL-3.0-only
// Qt-Security score:significant reason:default

#include "qhttpserverhttp2protocolhandler_p.h"
#include "qhttpserverparser_p.h"

#include <QtCore/qlist.h>
#include <QtCore/qloggingcategory.h>
#include <QtHttpServer/qabstracthttpserver.h>
#include <QtHttpServer/qhttpserver.h>
#include <QtHttpServer/qhttpserverresponse.h>
#include <QtHttpServer/qhttpserverrequestbodystream.h>
#include <QtNetwork/private/qhttp2connection_p.h>
#include <QtNetwork/qtcpsocket.h>

#include <private/qhttpserverrequest_p.h>
#include <private/qhttpserverliterals_p.h>
#include <private/qhttpserverresponder_p.h>

#include <utility>

QT_BEGIN_NAMESPACE

using namespace Qt::StringLiterals;

Q_STATIC_LOGGING_CATEGORY(lcHttpServerHttp2Handler, "qt.httpserver.http2handler")

namespace {

void toHeaderPairs(HPack::HttpHeader &fields, const QHttpHeaders &headers)
{
    for (qsizetype i = 0; i < headers.size(); ++i) {
        const auto name = headers.nameAt(i);
        fields.push_back(HPack::HeaderField(QByteArray(name.data(), name.size()).toLower(),
                                            headers.valueAt(i).toByteArray()));
    }
}

} // anonymous namespace

QHttpServerHttp2ProtocolHandler::QHttpServerHttp2ProtocolHandler(QAbstractHttpServer *server,
                                                                 QIODevice *socket,
                                                                 QHttpServerRequestFilter *filter)
    : QHttpServerStream(socket, filter, server),
      m_server(server),
      m_socket(socket),
      m_tcpSocket(qobject_cast<QTcpSocket *>(socket)),
      m_filter(filter)
{
    socket->setParent(this);

    m_connection = QHttp2Connection::createDirectServerConnection(socket,
                                                                  server->http2Configuration());
    if (!m_connection)
        return;

    Q_ASSERT(m_tcpSocket);

    connect(m_tcpSocket,
            &QTcpSocket::readyRead,
            m_connection,
            &QHttp2Connection::handleReadyRead);

    connect(m_tcpSocket,
            &QTcpSocket::disconnected,
            m_connection,
            &QHttp2Connection::handleConnectionClosure);

    connect(m_tcpSocket,
            &QTcpSocket::disconnected,
            this,
            &QHttpServerHttp2ProtocolHandler::socketDisconnected);

    connect(m_connection,
            &QHttp2Connection::newIncomingStream,
            this,
            &QHttpServerHttp2ProtocolHandler::onStreamCreated);

    connect(m_connection,
            &QHttp2Connection::connectionClosed,
            m_tcpSocket,
            &QTcpSocket::disconnectFromHost,
            Qt::QueuedConnection);

    lastActiveTimer.start();
}

void QHttpServerHttp2ProtocolHandler::responderDestroyed(quint32 streamId)
{
    m_responderCounter--;
    disconnectResponder(streamId);
    m_responders.remove(streamId);
}

void QHttpServerHttp2ProtocolHandler::startHandlingRequest()
{
    m_responderCounter++;
}

void QHttpServerHttp2ProtocolHandler::socketDisconnected()
{
    for (auto it = m_bodyStreams.begin(), end = m_bodyStreams.end(); it != end; ++it)
        it.value()->emitErrorOccurred(u"Connection closed before body was fully received"_s);
    m_bodyStreams.clear();

    if (m_responderCounter == 0)
        deleteLater();
}

void QHttpServerHttp2ProtocolHandler::write(const QByteArray &body, const QHttpHeaders &headers,
                                            QHttpServerResponder::StatusCode status,
                                            quint32 streamId)
{
    QHttp2Stream *stream = getStream(streamId);
    if (!stream)
        return;

    writeHeadersAndStatus(headers, status, false, streamId);

    QBuffer *buffer = new QBuffer(stream);
    buffer->setData(body);
    buffer->open(QIODevice::ReadOnly);

    connect(stream, &QHttp2Stream::uploadFinished, buffer, &QObject::deleteLater);
    stream->sendDATA(buffer, true);
    disconnectResponder(streamId);
    m_responders.remove(streamId);
}

void QHttpServerHttp2ProtocolHandler::write(QHttpServerResponder::StatusCode status,
                                            quint32 streamId)
{
    QHttpHeaders headers;
    headers.append(QHttpHeaders::WellKnownHeader::ContentType,
                   QHttpServerLiterals::contentTypeXEmpty());
    headers.append(QHttpHeaders::WellKnownHeader::ContentLength, "0");

    // RFC 9113, 8.1
    // A HEADERS frame with the END_STREAM flag set that carries
    // an informational status code is malformed
    bool isInfoStatus = QHttpServerResponder::StatusCode::Continue <= status
                        && status < QHttpServerResponder::StatusCode::Ok;
    writeHeadersAndStatus(headers, status, !isInfoStatus, streamId);
    disconnectResponder(streamId);
    m_responders.remove(streamId);
}

void QHttpServerHttp2ProtocolHandler::write(QIODevice *data, const QHttpHeaders &headers,
                                  QHttpServerResponder::StatusCode status, quint32 streamId)
{
    std::unique_ptr<QIODevice, QScopedPointerDeleteLater> input(data);

    QHttp2Stream *stream = getStream(streamId);
    if (!stream)
        return;

    if (!input->isOpen()) {
        if (!input->open(QIODevice::ReadOnly)) {
            // TODO Add developer error handling
            qCDebug(lcHttpServerHttp2Handler, "500: Could not open device %ls",
                    qUtf16Printable(input->errorString()));
            write(QHttpServerResponder::StatusCode::InternalServerError, streamId);
            return;
        }
    } else if (!(input->openMode() & QIODevice::ReadOnly)) {
        // TODO Add developer error handling
        qCDebug(lcHttpServerHttp2Handler) << "500: Device is opened in a wrong mode"
                                          << input->openMode();
        write(QHttpServerResponder::StatusCode::InternalServerError, streamId);
        return;
    }

    QHttpHeaders allHeaders(headers);
    if (!data->isSequential()) { // Non-sequential QIODevice should know its data size
        allHeaders.append(QHttpHeaders::WellKnownHeader::ContentLength,
                          QByteArray::number(data->size()));
    }

    writeHeadersAndStatus(headers, status, false, streamId);

    input->setParent(stream);
    connect(stream, &QHttp2Stream::uploadFinished, input.get(), &QObject::deleteLater);
    stream->sendDATA(input.release(), true);
    disconnectResponder(streamId);
    m_responders.remove(streamId);
}

void QHttpServerHttp2ProtocolHandler::writeBeginChunked(const QHttpHeaders &headers,
                                                        QHttpServerResponder::StatusCode status,
                                                        quint32 streamId)
{
    writeHeadersAndStatus(headers, status, false, streamId);
}

void QHttpServerHttp2ProtocolHandler::writeChunk(const QByteArray &body, quint32 streamId)
{
    enqueueChunk(body, false, {}, streamId);
}

void QHttpServerHttp2ProtocolHandler::writeEndChunked(const QByteArray &body,
                                                      const QHttpHeaders &trailers,
                                                      quint32 streamId)
{
    enqueueChunk(body, true, trailers, streamId);
    disconnectResponder(streamId);
    m_responders.remove(streamId);
}

void QHttpServerHttp2ProtocolHandler::enqueueChunk(const QByteArray &body, bool allEnqueued,
                                                   const QHttpHeaders &trailers, quint32 streamId)
{
    QHttp2Stream *stream = getStream(streamId);
    if (!stream)
        return;

    auto &queue = m_streamQueue[streamId];

    if (!trailers.isEmpty()) {
        Q_ASSERT(queue.trailers.empty());
        toHeaderPairs(queue.trailers, trailers);
    }

    queue.data.enqueue(body);
    if (allEnqueued)
        queue.allEnqueued = true;

    if (!stream->isUploadingDATA())
        sendToStream(streamId);
}

void QHttpServerHttp2ProtocolHandler::writeHeadersAndStatus(const QHttpHeaders &headers,
                               QHttpServerResponder::StatusCode status,
                               bool endStream, quint32 streamId)
{
    QHttp2Stream *stream = getStream(streamId);
    if (!stream)
        return;

    HPack::HttpHeader h;
    h.push_back(HPack::HeaderField(":status", QByteArray::number(quint32(status))));
    toHeaderPairs(h, headers);
    stream->sendHEADERS(h, endStream);
}

QHttp2Stream *QHttpServerHttp2ProtocolHandler::getStream(quint32 streamId) const
{
    QHttp2Stream *stream = m_connection->getStream(streamId);
    Q_ASSERT(stream);

    if (stream && stream->isActive())
        return stream;

    return nullptr;
}

void QHttpServerHttp2ProtocolHandler::onStreamCreated(QHttp2Stream *stream)
{
    const quint32 id = stream->streamID();
    m_streamQueue.insert(id, QHttpServerHttp2Queue());

    auto onStateChanged = [this, id](QHttp2Stream::State newState) {
        switch (newState) {
        case QHttp2Stream::State::HalfClosedRemote:
            onStreamHalfClosed(id);
            break;
        case QHttp2Stream::State::Closed:
            onStreamClosed(id);
            break;
        default:
            break;
        }
    };

    m_streamConnections[id] = {
                   connect(stream,
                           &QHttp2Stream::stateChanged,
                           this,
                           onStateChanged,
                           Qt::QueuedConnection),

                   connect(stream, &QHttp2Stream::uploadFinished, this,
                           [this, id]() { sendToStream(id); }),

                   connect(stream, &QHttp2Stream::headersReceived, this,
                           [this, id](const HPack::HttpHeader &headers, bool endStream) {
                               onHeadersReceived(id, headers, endStream);
                           }),

                   connect(stream, &QHttp2Stream::dataReceived, this,
                           [this, id](const QByteArray &data, bool endStream) {
                               onDataReceived(id, data, endStream);
                           }),
    };

    lastActiveTimer.restart();
}

void QHttpServerHttp2ProtocolHandler::onStreamHalfClosed(quint32 streamId)
{
    auto stream = m_connection->getStream(streamId);
    Q_ASSERT(stream);
    if (!stream)
        return;

    auto &metaData = m_streamData[streamId];
    if (metaData.claimed)
        return;

    auto requestReceived = parser.parse(stream);
    if (!requestReceived) {
        // The request is malformed (e.g. an invalid Content-Length). Reset the
        // stream with PROTOCOL_ERROR (RFC 9113 8.1.1) instead of silently dropping
        // it, so the peer learns the request was rejected.
        stream->sendRST_STREAM(Http2::PROTOCOL_ERROR);
        return;
    }

    metaData.claimed = true;

#if QT_CONFIG(ssl)
    auto request = QHttpServerRequest::create(parser, sslConfiguration);
#else
    auto request = QHttpServerRequest::create(parser);
#endif

    qCDebug(lcHttpServerHttp2Handler) << "Request:" << request;

    QHttpServerResponder responder(this);
    responder.d_ptr->m_streamId = streamId;
    connectResponder(responder.d_ptr);
    m_responders.insert(streamId, responder.d_ptr);

    const QHostAddress peerAddress = m_tcpSocket->peerAddress();
    if (!m_filter->isRequestAllowed(peerAddress)) {
        responder.sendResponse(
                QHttpServerResponse(QHttpServerResponder::StatusCode::Forbidden));
        // Don't keep serving a peer that is not allowed. QHttp2Connection::close()
        // sends GOAWAY to the peer, but doesn't close the socket, so also queue a
        // disconnect. It is queued, so that the 403 and the GOAWAY frame are
        // written first, and so that the socket isn't closed while
        // QHttp2Connection is emitting the signal that got us here. The final
        // GOAWAY of the graceful shutdown is not awaited: further streams from
        // this peer would be answered with 403 anyway.
        if (!m_connection->isGoingAway()) {
            m_connection->close();
            QMetaObject::invokeMethod(m_tcpSocket, &QTcpSocket::disconnectFromHost,
                                      Qt::QueuedConnection);
        }
    } else if (!m_filter->isRequestWithinRate(peerAddress)) {
        responder.sendResponse(
                QHttpServerResponse(QHttpServerResponder::StatusCode::TooManyRequests));
    } else if (!m_server->handleRequest(request, responder)) {
        m_server->missingHandler(request, responder);
    }
}

void QHttpServerHttp2ProtocolHandler::onStreamClosed(quint32 streamId)
{
    qCDebug(lcHttpServerHttp2Handler)
            << "Closed stream" << streamId << "from client" << parser.getClientIpAddressAndPort();
    auto connections = m_streamConnections.take(streamId);
    for (auto &c : connections)
        disconnect(c);

    m_streamQueue.remove(streamId);
    auto bodyStream = m_bodyStreams.take(streamId);
    if (bodyStream)
        bodyStream->emitErrorOccurred(u"Stream closed before body was fully received"_s);
    auto responder = m_responders.take(streamId);
    if (responder)
        responder->cancel();
    m_streamData.remove(streamId);
}

void QHttpServerHttp2ProtocolHandler::onHeadersReceived(quint32 streamId,
                                                        const HPack::HttpHeader &headers,
                                                        bool endStream)
{
    auto stream = m_connection->getStream(streamId);
    Q_ASSERT(stream);
    if (!stream)
        return;

    auto &metaData = m_streamData[streamId];
    if (metaData.done) {
        if (headers.size() > 0) {
            qCDebug(lcHttpServerHttp2Handler)
                    << "Discarding received headers on stream" << streamId
                    << "closed by server from client" << parser.getClientIpAddressAndPort();
        }
        return;
    }

    const bool isInitialHeaders = !metaData.initialHeadersProcessed;
    if (isInitialHeaders)
        metaData.initialHeadersProcessed = true;

    metaData.numberOfHeaders += headers.size();
    if (!m_filter->isNumberOfHeaderFieldsAllowed(metaData.numberOfHeaders)) {
        write(QHttpServerResponder::StatusCode::RequestHeaderFieldsTooLarge, streamId);
        metaData.done = true;
        qCDebug(lcHttpServerHttp2Handler)
                << "Number of header fields, currently at" << metaData.numberOfHeaders
                << "is too large for stream" << streamId << "from client"
                << parser.getClientIpAddressAndPort();
        return;
    }

    qsizetype size = 0;
    for (auto &header : headers) {
        if (header.name == ":path") {
            if (!m_filter->isUrlSizeAllowed(header.value.size())) {
                write(QHttpServerResponder::StatusCode::UriTooLong, streamId);
                metaData.done = true;
                qCDebug(lcHttpServerHttp2Handler)
                        << "URI too long at" << header.value.size() << "bytes for stream"
                        << streamId << "from client" << parser.getClientIpAddressAndPort();
                return;
            }
        }

        qsizetype headerFieldSize = header.name.size() + header.value.size();
        if (!m_filter->isHeaderFieldSizeAllowed(headerFieldSize)) {
            write(QHttpServerResponder::StatusCode::RequestHeaderFieldsTooLarge, streamId);
            metaData.done = true;
            QByteArrayView name(header.name.data(), qMin(50, header.name.size()));
            qCDebug(lcHttpServerHttp2Handler)
                    << "Header field" << name << "too large for stream" << streamId << "at"
                    << headerFieldSize << "bytes from client" << parser.getClientIpAddressAndPort();
            return;
        }
        size += headerFieldSize;
    }

    metaData.headersSize += size;
    if (!m_filter->isTotalHeaderSizeAllowed(metaData.headersSize)) {
        write(QHttpServerResponder::StatusCode::RequestHeaderFieldsTooLarge, streamId);
        metaData.done = true;
        qCDebug(lcHttpServerHttp2Handler) << "Total header size too large, currently at"
                                          << metaData.headersSize << "bytes, for stream" << streamId
                                          << "from client" << parser.getClientIpAddressAndPort();
        return;
    }

    if (isInitialHeaders)
        handleStreamingRequest(streamId, stream, endStream);
}

void QHttpServerHttp2ProtocolHandler::onDataReceived(quint32 streamId,
                                                     const QByteArray &data,
                                                     bool endStream)
{
    auto stream = m_connection->getStream(streamId);
    Q_ASSERT(stream);
    if (!stream)
        return;

    const qsizetype size = data.size();

    auto &metaData = m_streamData[streamId];
    if (metaData.done) {
        if (size > 0) {
            stream->clearDownloadBuffer();
            qCDebug(lcHttpServerHttp2Handler)
                    << "Discarding received data on stream" << streamId
                    << "closed by server from client" << parser.getClientIpAddressAndPort();
        }
        return;
    }

    metaData.dataSize += size;
    if (!m_filter->isBodySizeAllowed(metaData.dataSize)) {
        write(QHttpServerResponder::StatusCode::PayloadTooLarge, streamId);
        metaData.done = true;
        stream->clearDownloadBuffer();
        if (auto bodyStream = m_bodyStreams.take(streamId))
            bodyStream->emitErrorOccurred(QStringLiteral("Request body too large"));
        qCDebug(lcHttpServerHttp2Handler)
                << "Body too large, currently at" << metaData.dataSize << "bytes, for stream"
                << streamId << "from client" << parser.getClientIpAddressAndPort();
        return;
    }

    if (metaData.streamingMode) {
        // The peer is still sending on this stream
        metaData.lastActivity.restart();

        if (auto bodyStream = m_bodyStreams.value(streamId)) {
            if (size) {
                bodyStream->addBytesReceived(size);
                bodyStream->emitDataReceived(data);
            }

            if (endStream)
                finishStreamingRequest(streamId);
        }

        stream->clearDownloadBuffer();
    }
}

void QHttpServerHttp2ProtocolHandler::handleStreamingRequest(quint32 streamId,
                                                             QHttp2Stream *stream,
                                                             bool endStream)
{
    auto &metaData = m_streamData[streamId];
    if (metaData.claimed || metaData.done)
        return;

    if (!parser.parse(stream)) {
        // The request is malformed: reset the stream with PROTOCOL_ERROR
        // (RFC 9113 8.1.1), as onStreamHalfClosed() does.
        stream->sendRST_STREAM(Http2::PROTOCOL_ERROR);
        return;
    }

#if QT_CONFIG(ssl)
    auto request = QHttpServerRequest::create(parser, sslConfiguration);
#else
    auto request = QHttpServerRequest::create(parser);
#endif

    if (!m_server->isStreamingRoute(request))
        return;

    metaData.claimed = true;
    metaData.streamingMode = true;
    metaData.lastActivity.start();

    if (!m_filter->isRequestAllowed(m_tcpSocket->peerAddress())) {
        write(QHttpServerResponder::StatusCode::Forbidden, streamId);
        metaData.done = true;
        metaData.streamingMode = false;
        return;
    }

    if (!m_filter->isRequestWithinRate(m_tcpSocket->peerAddress())) {
        write(QHttpServerResponder::StatusCode::TooManyRequests, streamId);
        metaData.done = true;
        metaData.streamingMode = false;
        return;
    }

    auto bodyStream = std::make_shared<QHttpServerRequestBodyStream>();
    bodyStream->setTotalBytes(parser.bodyLength);
    request.d->bodyStream = bodyStream.get();
    request.d->sharedBodyStream = bodyStream;
    m_bodyStreams.insert(streamId, bodyStream);

    qCDebug(lcHttpServerHttp2Handler) << "Streaming request:" << request;

    QHttpServerResponder responder(this);
    responder.d_ptr->m_streamId = streamId;
    connectResponder(responder.d_ptr);
    m_responders.insert(streamId, responder.d_ptr);

    if (!m_server->handleRequest(request, responder))
        m_server->missingHandler(request, responder);

    if (endStream)
        finishStreamingRequest(streamId);
}

void QHttpServerHttp2ProtocolHandler::finishStreamingRequest(quint32 streamId)
{
    auto bodyStream = m_bodyStreams.take(streamId);
    if (!bodyStream)
        return;

    auto &metaData = m_streamData[streamId];
    metaData.streamingMode = false;
    bodyStream->emitFinished();
}

void QHttpServerHttp2ProtocolHandler::checkKeepAliveTimeout()
{
    // Like a partially received HTTP/1.1 body, a streaming request body has
    // to keep arriving: a stream on which the peer stopped sending it for
    // longer than the keep-alive timeout is reset, which onStreamClosed()
    // reports via QHttpServerRequestBodyStream::errorOccurred. The other
    // streams on the connection are not affected.
    const auto timeout = m_server->configuration().keepAliveTimeout();

    // Collect the streams first and reset them afterwards: sendRST_STREAM()
    // emits stateChanged(), so slots may modify m_streamData while it runs.
    QList<quint32> stalledStreams;
    for (auto it = m_streamData.cbegin(), end = m_streamData.cend(); it != end; ++it) {
        if (it->streamingMode && it->lastActivity.durationElapsed() > timeout)
            stalledStreams.append(it.key());
    }

    for (const quint32 streamId : std::as_const(stalledStreams)) {
        if (auto stream = m_connection->getStream(streamId))
            stream->sendRST_STREAM(Http2::CANCEL);
    }

    if (m_streamQueue.size() > 0 || m_responderCounter > 0)
        return;

    if (lastActiveTimer.durationElapsed() > timeout) {
        m_connection->close();
        m_tcpSocket->abort();
    }
}

void QHttpServerHttp2ProtocolHandler::sendToStream(quint32 streamId)
{
    QHttp2Stream *stream = getStream(streamId);
    if (!stream)
        return;

    if (stream->isUploadingDATA())
        return;

    auto &queue = m_streamQueue[streamId];
    if (!queue.data.isEmpty()) {
        QBuffer *buffer = new QBuffer(stream);
        buffer->setData(queue.data.dequeue());
        buffer->open(QIODevice::ReadOnly);
        connect(stream, &QHttp2Stream::uploadFinished, buffer, &QObject::deleteLater);
        bool endStream = queue.allEnqueued && queue.data.isEmpty() && queue.trailers.empty();
        stream->sendDATA(buffer, endStream);
    } else if (!queue.trailers.empty()) {
        stream->sendHEADERS(queue.trailers, true);
        queue.trailers.clear();
    }
}

QT_END_NAMESPACE
