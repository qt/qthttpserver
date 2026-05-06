// Copyright (C) 2024 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR GPL-3.0-only
// Qt-Security score:significant reason:default

#include "qhttpserverhttp1protocolhandler_p.h"

#include <QtCore/qloggingcategory.h>
#include <QtCore/qmetaobject.h>
#include <QtCore/qthread.h>
#include <QtCore/qpointer.h>
#include <QtHttpServer/qabstracthttpserver.h>
#include <QtHttpServer/qhttpserverrequest.h>
#include <QtHttpServer/qhttpserverresponder.h>
#include <QtHttpServer/qhttpserverresponse.h>
#include <QtHttpServer/qhttpserverrequestbodystream.h>
#include <QtHttpServer/qhttpserver.h>
#if QT_CONFIG(localserver)
#include <QtNetwork/qlocalsocket.h>
#endif
#include <QtNetwork/qtcpsocket.h>

#include <private/qabstracthttpserver_p.h>
#include <private/qhttpserverliterals_p.h>
#include <private/qhttpserverrequest_p.h>

QT_BEGIN_NAMESPACE

using namespace Qt::StringLiterals;

Q_STATIC_LOGGING_CATEGORY(lcHttpServerHttp1Handler, "qt.httpserver.http1handler")

// https://www.w3.org/Protocols/rfc2616/rfc2616-sec10.html
static const std::map<QHttpServerResponder::StatusCode, QByteArray> statusString{
#define XX(name, string) { QHttpServerResponder::StatusCode::name, QByteArrayLiteral(string) }
    XX(Continue, "Continue"),
    XX(SwitchingProtocols, "Switching Protocols"),
    XX(Processing, "Processing"),
    XX(Ok, "OK"),
    XX(Created, "Created"),
    XX(Accepted, "Accepted"),
    XX(NonAuthoritativeInformation, "Non-Authoritative Information"),
    XX(NoContent, "No Content"),
    XX(ResetContent, "Reset Content"),
    XX(PartialContent, "Partial Content"),
    XX(MultiStatus, "Multi-Status"),
    XX(AlreadyReported, "Already Reported"),
    XX(IMUsed, "I'm Used"),
    XX(MultipleChoices, "Multiple Choices"),
    XX(MovedPermanently, "Moved Permanently"),
    XX(Found, "Found"),
    XX(SeeOther, "See Other"),
    XX(NotModified, "Not Modified"),
    XX(UseProxy, "Use Proxy"),
    XX(TemporaryRedirect, "Temporary Redirect"),
    XX(PermanentRedirect, "Permanent Redirect"),
    XX(BadRequest, "Bad Request"),
    XX(Unauthorized, "Unauthorized"),
    XX(PaymentRequired, "Payment Required"),
    XX(Forbidden, "Forbidden"),
    XX(NotFound, "Not Found"),
    XX(MethodNotAllowed, "Method Not Allowed"),
    XX(NotAcceptable, "Not Acceptable"),
    XX(ProxyAuthenticationRequired, "Proxy Authentication Required"),
    XX(RequestTimeout, "Request Timeout"),
    XX(Conflict, "Conflict"),
    XX(Gone, "Gone"),
    XX(LengthRequired, "Length Required"),
    XX(PreconditionFailed, "Precondition Failed"),
    XX(PayloadTooLarge, "Request Entity Too Large"),
    XX(UriTooLong, "Request-URI Too Long"),
    XX(UnsupportedMediaType, "Unsupported Media Type"),
    XX(RequestRangeNotSatisfiable, "Requested Range Not Satisfiable"),
    XX(ExpectationFailed, "Expectation Failed"),
    XX(ImATeapot, "I'm a teapot"),
    XX(MisdirectedRequest, "Misdirected Request"),
    XX(UnprocessableEntity, "Unprocessable Entity"),
    XX(Locked, "Locked"),
    XX(FailedDependency, "Failed Dependency"),
    XX(UpgradeRequired, "Upgrade Required"),
    XX(PreconditionRequired, "Precondition Required"),
    XX(TooManyRequests, "Too Many Requests"),
    XX(RequestHeaderFieldsTooLarge, "Request Header Fields Too Large"),
    XX(UnavailableForLegalReasons, "Unavailable For Legal Reasons"),
    XX(InternalServerError, "Internal Server Error"),
    XX(NotImplemented, "Not Implemented"),
    XX(BadGateway, "Bad Gateway"),
    XX(ServiceUnavailable, "Service Unavailable"),
    XX(GatewayTimeout, "Gateway Timeout"),
    XX(HttpVersionNotSupported, "HTTP Version Not Supported"),
    XX(VariantAlsoNegotiates, "Variant Also Negotiates"),
    XX(InsufficientStorage, "Insufficient Storage"),
    XX(LoopDetected, "Loop Detected"),
    XX(NotExtended, "Not Extended"),
    XX(NetworkAuthenticationRequired, "Network Authentication Required"),
    XX(NetworkConnectTimeoutError, "Network Connect Timeout Error"),
#undef XX
};

template <qint64 BUFFERSIZE = 128 * 1024>
struct QHttpServerHttp1IOChunkedTransfer
{
    // TODO This is not the fastest implementation, as it does read & write
    // in a sequential fashion, but these operation could potentially overlap.
    // TODO Can we implement it without the buffer? Direct write to the target buffer
    // would be great.

    static constexpr qint64 bufferSize = BUFFERSIZE;
    static constexpr qint64 targetWriteBufferSaturation = bufferSize / 2;
    char buffer[BUFFERSIZE];
    qint64 beginIndex = -1;
    qint64 endIndex = -1;
    QPointer<QIODevice> source;
    const QPointer<QIODevice> sink;
    QMetaObject::Connection bytesWrittenConnection;
    QMetaObject::Connection readyReadConnection;
    QMetaObject::Connection readChannelFinished;
    QPointer<QHttpServerHttp1ProtocolHandler> handler;
    bool inRead = false;
    bool gotReadChannelFinished = false;
    bool writingIsComplete = false;
    bool useHttp1_1 = false;

    QHttpServerHttp1IOChunkedTransfer(QIODevice *input, QIODevice *output, bool http1_1,
                                      QHttpServerHttp1ProtocolHandler *callback) :
          source(input),
          sink(output),
          bytesWrittenConnection(connectToBytesWritten(this, output)),
          readyReadConnection(QObject::connect(source.data(), &QIODevice::readyRead, source.data(),
                                               [this]() { readFromInput(); })),
          readChannelFinished(QObject::connect(source.data(), &QIODevice::readChannelFinished,
                                               source.data(),
                                               [this]() { readChannelFinishedHandler(); })),
          handler(callback),
          useHttp1_1(http1_1)
    {
        QObject::connect(sink.data(), &QObject::destroyed, source.data(), &QObject::deleteLater);
        QObject::connect(source.data(), &QObject::destroyed, source.data(), [this]() {
            delete this;
        });
        readFromInput();
    }

    ~QHttpServerHttp1IOChunkedTransfer()
    {
        QObject::disconnect(bytesWrittenConnection);
        QObject::disconnect(readyReadConnection);
        QObject::disconnect(readChannelFinished);
    }

    static QMetaObject::Connection connectToBytesWritten(QHttpServerHttp1IOChunkedTransfer *that,
                                                         QIODevice *device)
    {
        auto send = [that]() { that->writeToOutput(); };
#if QT_CONFIG(ssl)
        if (auto *sslSocket = qobject_cast<QSslSocket *>(device)) {
            return QObject::connect(sslSocket, &QSslSocket::encryptedBytesWritten, sslSocket,
                                    std::move(send));
        }
#endif
        return QObject::connect(device, &QIODevice::bytesWritten, device, std::move(send));
    }

    inline bool isBufferEmpty()
    {
        Q_ASSERT(beginIndex <= endIndex);
        return beginIndex == endIndex;
    }

    void readChannelFinishedHandler()
    {
        gotReadChannelFinished = true;
        readFromInput();
    }

    void readFromInput()
    {
        if (inRead)
            return;
        if (source.isNull())
            return;

        if (!isBufferEmpty()) // We haven't consumed all the data yet.
            return;
        QScopedValueRollback inReadGuard(inRead, true);

        while (isBufferEmpty()) {
            beginIndex = 0;
            endIndex = source->read(buffer, bufferSize);
            if (endIndex < 0) {
                endIndex = 0; // Mark the buffer as empty
                if (!source->isSequential()) {
                    qCWarning(lcHttpServerHttp1Handler, "Error reading chunk: %ls",
                              qUtf16Printable(source->errorString()));
                    return;
                }
            }
            if (endIndex == 0) { // Nothing was read
                if (!writingIsComplete
                    && ((!source->isSequential() && source->atEnd()) || gotReadChannelFinished))
                    completeWriting();
                return;
            }
            memset(buffer + endIndex, 0, sizeof(buffer) - std::size_t(endIndex));
            writeToOutput();
        }
    }

    void writeToOutput()
    {
        if (sink.isNull() || source.isNull())
            return;
        if (isBufferEmpty())
            return;

        // If downstream has enough data to write already,
        // don't bother writing more now. That would only lead to
        // higher, unnecessary memory usage.
        if (sink->bytesToWrite() >= targetWriteBufferSaturation)
            return;
#if QT_CONFIG(ssl)
        if (auto *sslSocket = qobject_cast<QSslSocket *>(sink.data())) {
            const qint64 budget = targetWriteBufferSaturation - sink->bytesToWrite();
            if (sslSocket->encryptedBytesToWrite() >= budget)
                return;
        }
#endif

        if (useHttp1_1 && source->isSequential()) {
            sink->write(QByteArray::number(endIndex - beginIndex, 16));
            sink->write("\r\n");
        }
        const auto writtenBytes = sink->write(buffer + beginIndex, endIndex - beginIndex);
        if (writtenBytes < 0) {
            qCWarning(lcHttpServerHttp1Handler, "Error writing chunk: %ls",
                      qUtf16Printable(sink->errorString()));
            return;
        }
        if (useHttp1_1 && source->isSequential())
            sink->write("\r\n");
        beginIndex += writtenBytes;
        if (isBufferEmpty() && !inRead)
            readFromInput();
    }

    void completeWriting()
    {
        if (sink.isNull())
            return;
        Q_ASSERT(!source.isNull());
        Q_ASSERT(isBufferEmpty());

        if (source->isSequential()) {
            if (useHttp1_1)
                sink->write("0\r\n\r\n");
        }
        source->deleteLater();
        writingIsComplete = true;
        if (!handler.isNull())
            handler->completeWriting();
    }
};

QHttpServerHttp1ProtocolHandler::QHttpServerHttp1ProtocolHandler(QAbstractHttpServer *server,
                                                                 QIODevice *socket,
                                                                 QHttpServerRequestFilter *filter,
                                                                 QHttpServerConfiguration *config)
    : QHttpServerStream(socket, filter, server),
      server(server),
      socket(socket),
      tcpSocket(qobject_cast<QTcpSocket *>(socket)),
#if QT_CONFIG(localserver)
      localSocket(qobject_cast<QLocalSocket*>(socket)),
#endif
      m_filter(filter),
      m_configuration(config)
{
    socket->setParent(this);

    if (tcpSocket) {
        qCDebug(lcHttpServerHttp1Handler) << "Connection from:" << tcpSocket->peerAddress();
        connect(socket, &QTcpSocket::readyRead,
                this, &QHttpServerHttp1ProtocolHandler::handleReadyRead);
        connect(tcpSocket, &QTcpSocket::disconnected,
                this, &QHttpServerHttp1ProtocolHandler::socketDisconnected);
#if QT_CONFIG(localserver)
    } else if (localSocket) {
        qCDebug(lcHttpServerHttp1Handler) << "Connection from:" << localSocket->serverName();
        connect(socket, &QLocalSocket::readyRead,
                this, &QHttpServerHttp1ProtocolHandler::handleReadyRead);
        connect(localSocket, &QLocalSocket::disconnected,
                this, &QHttpServerHttp1ProtocolHandler::socketDisconnected);
#endif
    }

    lastActiveTimer.start();
}

void QHttpServerHttp1ProtocolHandler::responderDestroyed(quint32 streamId)
{
    disconnectResponder(streamId);
    Q_ASSERT(QThread::currentThread() == thread());
    if (protocolChanged) {
        deleteLater();
        return;
    }
    Q_ASSERT(handlingRequest);
    handlingRequest = false;
    // A streaming request is not done until its body has been fully received
    // as well; finishStreamingRequest() resumes listening in that case.
    if (streamingMode)
        return;

    if (state == TransferState::Ready)
        resumeListening();
}

void QHttpServerHttp1ProtocolHandler::resumeListening()
{
    // If the last response closed the connection, the disconnect is already
    // queued: don't read and handle any further (pipelined) requests.
    if (tcpSocket) {
        if (tcpSocket->state() != QAbstractSocket::ConnectedState) {
            deleteLater();
        } else if (!closeAfterCurrentRequest()) {
            connect(tcpSocket, &QTcpSocket::readyRead,
                    this, &QHttpServerHttp1ProtocolHandler::handleReadyRead);
            QMetaObject::invokeMethod(tcpSocket, &QTcpSocket::readyRead, Qt::QueuedConnection);
        }
#if QT_CONFIG(localserver)
    } else if (localSocket) {
        if (localSocket->state() != QLocalSocket::ConnectedState) {
            deleteLater();
        } else if (!closeAfterCurrentRequest()) {
            connect(localSocket, &QLocalSocket::readyRead,
                    this, &QHttpServerHttp1ProtocolHandler::handleReadyRead);
            QMetaObject::invokeMethod(localSocket, &QLocalSocket::readyRead, Qt::QueuedConnection);
        }
#endif
    }
}

void QHttpServerHttp1ProtocolHandler::startHandlingRequest()
{
    handlingRequest = true;
}

void QHttpServerHttp1ProtocolHandler::socketDisconnected()
{
    if (streamingMode) {
        auto stream = std::move(bodyStream);
        if (stream)
            stream->emitErrorOccurred(u"Connection closed before body was fully received"_s);
        streamingMode = false;
    }
    // A responder the application still holds keeps this handler alive until
    // responderDestroyed() runs, which then deletes it via resumeListening().
    if (!handlingRequest)
        deleteLater();
}

void QHttpServerHttp1ProtocolHandler::handleReadyRead()
{
    if (state != TransferState::Ready)
        return;

    if (streamingMode) {
        handleStreamingBody();
        return;
    }

    if (handlingRequest)
        return;

    lastActiveTimer.restart();

    if (!socket->isTransactionStarted())
        socket->startTransaction();

    // parse() clears the parser and starts on a new request when the previous
    // one is complete: forget that request's route decision along with it.
    if (parser.state == QHttpServerParser::State::AllDone)
        streamingRoute.reset();

    auto requestReceived = parser.parse(socket);
    if (!requestReceived) {
        if (tcpSocket)
            tcpSocket->disconnectFromHost();
#if QT_CONFIG(localserver)
        else if (localSocket)
            localSocket->disconnectFromServer();
#endif
        return;
    }

    // The route can only be matched once the request line and headers are
    // complete; a partial read of those has to wait for more data.
    if (parser.state != QHttpServerParser::State::ReadingData
        && parser.state != QHttpServerParser::State::AllDone) {
        return;
    }

#if QT_CONFIG(ssl)
    auto request = QHttpServerRequest::create(parser, sslConfiguration);
#else
    auto request = QHttpServerRequest::create(parser);
#endif

    // Decide once per request: handleReadyRead() runs again for every chunk
    // of a body that is not fully received yet.
    if (!streamingRoute)
        streamingRoute = server->isStreamingRoute(request);

    if (*streamingRoute) {
        socket->commitTransaction();
        handleStreamingRequest(std::move(request));
        return;
    }

    if (parser.state != QHttpServerParser::State::AllDone)
        return; // Partial read of the body

    qCDebug(lcHttpServerHttp1Handler) << "Request:" << request;
    useHttp1_1 = request.d->minorVersion == 1;
    auto connectionHeader =
            QByteArray(request.headers().value(QHttpHeaders::WellKnownHeader::Connection,
                                               useHttp1_1 ? "keep-alive" : "close")).toLower();
    keepAlive = connectionHeader.contains("keep-alive");

    QHttpServerResponder responder(this);
    connectResponder(responder.d_ptr);

    const QHostAddress peerAddress = tcpSocket ? tcpSocket->peerAddress()
                                               : QHostAddress::LocalHost;
    // Evaluate the filter before the WebSocket upgrade, so that a peer that is
    // not allowed, or is over its rate limit, neither reaches the upgrade
    // verifiers nor gets a WebSocket connection.
    const bool isRequestAllowed = m_filter->isRequestAllowed(peerAddress);
    // don't call isRequestWithinRate for denied peers
    const bool isRequestWithinRate = !isRequestAllowed
                                 || m_filter->isRequestWithinRate(peerAddress);
    const bool passesRequestFilter = isRequestAllowed && isRequestWithinRate;

#if defined(QT_WEBSOCKETS_LIB)
    if (auto *tcpSocket = qobject_cast<QTcpSocket*>(socket)) {
        if (parser.upgrade && passesRequestFilter) { // Upgrade
            const auto &upgradeValue = request.value(QByteArrayLiteral("upgrade"));
            if (upgradeValue.compare(QByteArrayLiteral("websocket"), Qt::CaseInsensitive) == 0) {
                const auto upgradeResponse = server->verifyWebSocketUpgrade(request);
                static const auto signal =
                        QMetaMethod::fromSignal(&QAbstractHttpServer::newWebSocketConnection);
                if (server->isSignalConnected(signal)
                    && upgradeResponse.type()
                            != QHttpServerWebSocketUpgradeResponse::ResponseType::PassToNext) {
                    if (upgradeResponse.type()
                        == QHttpServerWebSocketUpgradeResponse::ResponseType::Accept) {
                        // Socket will now be managed by websocketServer
                        protocolChanged = true;
                        socket->disconnect();
                        socket->rollbackTransaction();
                        socket->setParent(nullptr);
                        server->d_func()->websocketServer.handleConnection(tcpSocket);
                        Q_EMIT socket->readyRead();
                    } else {
                        qCDebug(lcHttpServerHttp1Handler, "WebSocket upgrade denied: %ls",
                                qUtf16Printable(QLatin1StringView(upgradeResponse.denyMessage())));
                        QByteArray buffer;
                        buffer.append("HTTP/1.1 ");
                        buffer.append(QByteArray::number(quint32(upgradeResponse.denyStatus())));
                        buffer.append(" ");
                        buffer.append(upgradeResponse.denyMessage());
                        buffer.append("\r\n\r\n");
                        tcpSocket->write(buffer);
                    }
                } else {
                    if (!server->isSignalConnected(signal)) {
                        qCWarning(lcHttpServerHttp1Handler,
                                  "WebSocket received but no slots connected to "
                                  "QWebSocketServer::newConnection");
                    }
                    server->missingHandler(request, responder);
                    tcpSocket->disconnectFromHost();
                }
                return;
            }
        }
    }
#endif // QT_WEBSOCKETS_LIB

    socket->commitTransaction();

    if (!isRequestAllowed) {
        // Don't keep serving a peer that is not allowed. Closing the
        // connection also discards any requests it has pipelined.
        forceClose = true;
        responder.sendResponse(
                QHttpServerResponse(QHttpServerResponder::StatusCode::Forbidden));
    } else if (!isRequestWithinRate) {
        responder.sendResponse(
                QHttpServerResponse(QHttpServerResponder::StatusCode::TooManyRequests));
    } else if (!server->handleRequest(request, responder)) {
        server->missingHandler(request, responder);
    }

    if (handlingRequest || state != TransferState::Ready)
        disconnect(socket, &QIODevice::readyRead, this, &QHttpServerHttp1ProtocolHandler::handleReadyRead);
    else if (socket->bytesAvailable() > 0)
        QMetaObject::invokeMethod(socket, &QIODevice::readyRead, Qt::QueuedConnection);
}

void QHttpServerHttp1ProtocolHandler::write(const QByteArray &body, const QHttpHeaders &headers,
                                        QHttpServerResponder::StatusCode status, quint32 streamId)
{
    Q_UNUSED(streamId);
    Q_ASSERT(state == TransferState::Ready);
    QHttpHeaders allHeaders(headers);
    addConnectionAndKeepAliveHeaders(allHeaders);
    writeStatusAndHeaders(status, allHeaders);
    write(body);
    state = TransferState::Ready;
    if (closeAfterCurrentRequest())
        closeConnection();
}

void QHttpServerHttp1ProtocolHandler::write(QHttpServerResponder::StatusCode status, quint32 streamId)
{
    Q_UNUSED(streamId);
    Q_ASSERT(state == TransferState::Ready);
    QHttpHeaders headers;
    headers.append(QHttpHeaders::WellKnownHeader::ContentType,
                   QHttpServerLiterals::contentTypeXEmpty());
    headers.append(QHttpHeaders::WellKnownHeader::ContentLength, "0");
    addConnectionAndKeepAliveHeaders(headers);
    writeStatusAndHeaders(status, headers);
    state = TransferState::Ready;
    if (closeAfterCurrentRequest())
        closeConnection();
}

void QHttpServerHttp1ProtocolHandler::write(QIODevice *data, const QHttpHeaders &headers,
                                        QHttpServerResponder::StatusCode status, quint32 streamId)
{
    Q_UNUSED(streamId);
    Q_ASSERT(state == TransferState::Ready);
    std::unique_ptr<QIODevice, QScopedPointerDeleteLater> input(data);

    input->setParent(nullptr);
    if (!input->isOpen()) {
        if (!input->open(QIODevice::ReadOnly)) {
            // TODO Add developer error handling
            qCDebug(lcHttpServerHttp1Handler, "500: Could not open device %ls",
                    qUtf16Printable(input->errorString()));
            write(QHttpServerResponder::StatusCode::InternalServerError, 0);
            return;
        }
    } else if (!(input->openMode() & QIODevice::ReadOnly)) {
        // TODO Add developer error handling
        qCDebug(lcHttpServerHttp1Handler) << "500: Device is opened in a wrong mode"
                                          << input->openMode();
        write(QHttpServerResponder::StatusCode::InternalServerError, 0);
        return;
    }

    QHttpHeaders allHeaders(headers);
    if (input->isSequential()) {
        if (useHttp1_1)
            allHeaders.append(QHttpHeaders::WellKnownHeader::TransferEncoding, "chunked");
        else
            keepAlive = false;
    } else { // Non-sequential QIODevice should know its data size
        allHeaders.append(QHttpHeaders::WellKnownHeader::ContentLength,
                          QByteArray::number(input->size()));
    }

    addConnectionAndKeepAliveHeaders(allHeaders);
    writeStatusAndHeaders(status, allHeaders);

    state = TransferState::IODeviceTransferBegun;
    // input takes ownership of the QHttpServerHttp1IOChunkedTransfer pointer inside his constructor
    new QHttpServerHttp1IOChunkedTransfer<>(input.release(), socket, useHttp1_1, this);
}

void QHttpServerHttp1ProtocolHandler::writeBeginChunked(const QHttpHeaders &headers,
                                                    QHttpServerResponder::StatusCode status,
                                                    quint32 streamId)
{
    Q_UNUSED(streamId);
    Q_ASSERT(state == TransferState::Ready);
    QHttpHeaders allHeaders(headers);
    if (useHttp1_1)
        allHeaders.append(QHttpHeaders::WellKnownHeader::TransferEncoding, "chunked");
    else
        keepAlive = false;

    addConnectionAndKeepAliveHeaders(allHeaders);
    writeStatusAndHeaders(status, allHeaders);
    state = TransferState::ChunkedTransferBegun;
}

void QHttpServerHttp1ProtocolHandler::writeChunk(const QByteArray &data, quint32 streamId)
{
    Q_UNUSED(streamId);
    Q_ASSERT(state == TransferState::ChunkedTransferBegun);

    if (data.length() == 0) {
        qCWarning(lcHttpServerHttp1Handler, "Chunk must have length > 0");
        return;
    }

    if (useHttp1_1) {
        write(QByteArray::number(data.length(), 16));
        write("\r\n");
    }
    write(data);
    if (useHttp1_1)
        write("\r\n");
}

void QHttpServerHttp1ProtocolHandler::writeEndChunked(const QByteArray &data,
                                                      const QHttpHeaders &trailers,
                                                      quint32 streamId)
{
    Q_UNUSED(streamId);
    Q_ASSERT(state == TransferState::ChunkedTransferBegun);
    writeChunk(data, 0);
    if (useHttp1_1) {
        write("0\r\n");
        for (qsizetype i = 0; i < trailers.size(); ++i) {
            const auto name = trailers.nameAt(i);
            const auto value = trailers.valueAt(i);
            writeHeader({ name.data(), name.size() }, value.toByteArray());
        }
        write("\r\n");
    } else {
        if (!trailers.isEmpty())
            qCWarning(lcHttpServerHttp1Handler, "Cannot send trailers for HTTP/1.0 connections.");
    }
    if (closeAfterCurrentRequest())
        closeConnection();

    state = TransferState::Ready;
}

void QHttpServerHttp1ProtocolHandler::writeStatusAndHeaders(QHttpServerResponder::StatusCode status,
                                                        const QHttpHeaders &headers)
{
    Q_ASSERT(state == TransferState::Ready);
    QByteArray payload;
    payload.append(useHttp1_1 ? "HTTP/1.1 " : "HTTP/1.0 ");
    payload.append(QByteArray::number(quint32(status)));
    const auto it = statusString.find(status);
    if (it != statusString.end()) {
        payload.append(" ");
        payload.append(statusString.at(status));
    }
    payload.append("\r\n");

    for (qsizetype i = 0; i < headers.size(); ++i) {
        const auto name = headers.nameAt(i);
        payload.append(QByteArrayView(name.data(), name.size()) + ": "
                       + headers.valueAt(i).toByteArray() + "\r\n");
    }
    payload.append("\r\n");
    write(payload);
    state = TransferState::HeadersSent;
}

void QHttpServerHttp1ProtocolHandler::writeHeader(const QByteArray &key, const QByteArray &value)
{
    write(key + ": " + value + "\r\n");
}

void QHttpServerHttp1ProtocolHandler::write(const QByteArray &ba)
{
    Q_ASSERT(QThread::currentThread() == thread());
    socket->write(ba);
}

void QHttpServerHttp1ProtocolHandler::write(const char *body, qint64 size)
{
    Q_ASSERT(QThread::currentThread() == thread());
    socket->write(body, size);
}

void QHttpServerHttp1ProtocolHandler::completeWriting()
{
    Q_ASSERT(state == TransferState::IODeviceTransferBegun);
    state = TransferState::Ready;
    if (closeAfterCurrentRequest()) {
        closeConnection();
    } else if (!handlingRequest && !streamingMode) {
        // While a request body is still being received, readyRead stays
        // connected and finishStreamingRequest() resumes when it's complete.
        resumeListening();
    }
}

void QHttpServerHttp1ProtocolHandler::addConnectionAndKeepAliveHeaders(QHttpHeaders &headers)
{
    if (!closeAfterCurrentRequest()) {
        headers.append(QHttpHeaders::WellKnownHeader::Connection, "keep-alive");
        headers.append(QHttpHeaders::WellKnownHeader::KeepAlive,
                       u"timeout=%1"_s.arg(m_configuration->keepAliveTimeout().count()));
    } else {
        headers.append(QHttpHeaders::WellKnownHeader::Connection, "close");
    }
}

void QHttpServerHttp1ProtocolHandler::checkKeepAliveTimeout()
{
    if (state != TransferState::Ready)
        return;

    // Don't abort under a handler that may still be writing its response.
    // A handler whose request body is still streaming may be alive but
    // merely waiting for the client, though: then, as for any other partially
    // received body, the timeout limits the client's inactivity
    // (handleStreamingBody() restarts the timer for every chunk).
    if (handlingRequest && !streamingMode)
        return;

    if (lastActiveTimer.durationElapsed() > server->configuration().keepAliveTimeout()) {
        if (tcpSocket)
            tcpSocket->abort();
#if QT_CONFIG(localserver)
        else if (localSocket)
            localSocket->abort();
#endif
    }
}

void QHttpServerHttp1ProtocolHandler::closeConnection()
{
    if (tcpSocket) {
        QMetaObject::invokeMethod(tcpSocket, &QTcpSocket::disconnectFromHost, Qt::QueuedConnection);
#if QT_CONFIG(localserver)
    } else if (localSocket) {
        QMetaObject::invokeMethod(localSocket, &QLocalSocket::disconnectFromServer,
                                  Qt::QueuedConnection);
#endif
    }
}

void QHttpServerHttp1ProtocolHandler::handleStreamingBody()
{
    if (!streamingMode || !bodyStream)
        return;

    // A peer closing the connection is reported by socketDisconnected(); until
    // more data arrives there is nothing to do (atEnd() would not tell: it is
    // true whenever no data is buffered, connection or not).
    if (socket->bytesAvailable() == 0)
        return;

    // The client is still sending: restart the inactivity timeout, as
    // handleReadyRead() does for every other chunk of a request.
    lastActiveTimer.restart();

    parser.parse(socket);

    if (parser.state == QHttpServerParser::State::AllDone)
        finishStreamingRequest(bodyStream);
}

void QHttpServerHttp1ProtocolHandler::finishStreamingRequest(
        std::shared_ptr<QHttpServerRequestBodyStream> stream)
{
    Q_ASSERT(streamingMode);
    Q_ASSERT(stream);
    bodyStream.reset();

    // Emit while still in streaming mode, so that a responder destroyed by a
    // slot connected to finished() leaves resuming the connection to us.
    stream->emitFinished();
    streamingMode = false;

    // Like for any request whose responder outlives handleReadyRead(): stop
    // reading while the application may still be writing its response, and let
    // responderDestroyed() (or completeWriting()) resume listening. Resume
    // right away if the responder is already gone.
    disconnect(socket, &QIODevice::readyRead,
               this, &QHttpServerHttp1ProtocolHandler::handleReadyRead);
    if (!handlingRequest && state == TransferState::Ready)
        resumeListening();
}

void QHttpServerHttp1ProtocolHandler::handleStreamingRequest(QHttpServerRequest &&request)
{
    useHttp1_1 = request.d->minorVersion == 1;
    auto connectionHeader =
            QByteArray(request.headers().value(QHttpHeaders::WellKnownHeader::Connection,
                                               useHttp1_1 ? "keep-alive" : "close")).toLower();
    keepAlive = connectionHeader.contains("keep-alive");

    const bool alreadyAllDone = (parser.state == QHttpServerParser::State::AllDone);
    QByteArray alreadyReceived;
    if (alreadyAllDone) {
        if (!parser.body.isEmpty())
            alreadyReceived = parser.body;
    } else {
        if (!parser.bodyBuffer.isEmpty())
            alreadyReceived = parser.bodyBuffer.readAll();
    }

    streamingMode = true;
    handlingRequest = true;

    QHttpServerResponder responder(this);
    connectResponder(responder.d_ptr);

    QHostAddress peerAddress = tcpSocket ? tcpSocket->peerAddress()
                                         : QHostAddress::LocalHost;
    if (!m_filter->isRequestAllowed(peerAddress)) {
        responder.sendResponse(
                QHttpServerResponse(QHttpServerResponder::StatusCode::Forbidden));
        closeConnection();
        return;
    }
    if (!m_filter->isRequestWithinRate(peerAddress)) {
        responder.sendResponse(
                QHttpServerResponse(QHttpServerResponder::StatusCode::TooManyRequests));
        closeConnection();
        return;
    }

    // Keep a local reference: the member can be unset while the handler runs
    // (e.g. by socketDisconnected()), and user code runs in handleRequest().
    auto stream = std::make_shared<QHttpServerRequestBodyStream>();
    bodyStream = stream;
    stream->setTotalBytes(parser.bodyLength);

    request.d->bodyStream = stream.get();
    request.d->sharedBodyStream = stream;

    if (!alreadyAllDone) {
        const std::weak_ptr<QHttpServerRequestBodyStream> weakStream = stream;
        parser.setBodyChunkCallback(
                [weakStream](const QByteArray &chunk) {
                    if (auto stream = weakStream.lock()) {
                        stream->addBytesReceived(chunk.size());
                        stream->emitDataReceived(chunk);
                    }
                });
    }

    if (!server->handleRequest(request, responder))
        server->missingHandler(request, responder);

    // The stream may have been finished or failed already, if user code
    // running in handleRequest() re-entered the event loop.
    if (!streamingMode)
        return;

    if (!alreadyReceived.isEmpty()) {
        stream->addBytesReceived(alreadyReceived.size());
        stream->emitDataReceived(alreadyReceived);
    }
    if (alreadyAllDone)
        finishStreamingRequest(stream);
    else if (socket->bytesAvailable() > 0)
        handleStreamingBody();
}

QT_END_NAMESPACE
