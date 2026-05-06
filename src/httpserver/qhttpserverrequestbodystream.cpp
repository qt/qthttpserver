// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR GPL-3.0-only

#include "qhttpserverrequestbodystream.h"
#include "qhttpserverrequestbodystream_p.h"

QT_BEGIN_NAMESPACE

/*!
    \class QHttpServerRequestBodyStream
    \since 6.14
    \inmodule QtHttpServer
    \brief Provides signal-based access to an HTTP request body as it arrives.

    QHttpServerRequestBodyStream is used with
    \l QHttpServer::route() to receive the HTTP request body
    incrementally via signals, instead of buffering the entire body in
    memory before the handler is invoked.

    The stream emits \l dataReceived whenever a new chunk of data arrives,
    \l finished when the entire body has been received, and
    \l errorOccurred if an error occurs during reception.

    \section1 Usage

    QHttpServerRequestBodyStream is designed to be used with
    \l QHttpServer::route(), which passes the stream as a
    \c std::shared_ptr. That shared pointer refers to the internally
    owned stream object and may be kept for asynchronous processing:

    \code
    server.route("/api/upload", QHttpServerRequest::Method::Post,
        [](const QHttpServerRequest &,
           const std::shared_ptr<QHttpServerRequestBodyStream> &body,
           QHttpServerResponder &&responder) {
             auto responderPtr = std::make_shared<QHttpServerResponder>(std::move(responder));
             auto file = std::make_shared<QFile>("/tmp/upload.bin");
             file->open(QIODevice::WriteOnly);

             QObject::connect(body.get(), &QHttpServerRequestBodyStream::dataReceived,
                              body.get(),
                              [file](const QByteArray &chunk) {
                                  file->write(chunk);
                              });
             QObject::connect(body.get(), &QHttpServerRequestBodyStream::finished,
                              body.get(),
                              [responderPtr, file]() {
                                  file->close();
                                  responderPtr->write(QHttpServerResponder::StatusCode::Ok);
                              });
        });
    \endcode

    \section1 Thread Safety

    All signals are emitted from the HTTP server's thread. Handlers must
    take care when accessing shared state from other threads.

    \sa QHttpServer::route(), QHttpServerResponder
*/

QHttpServerRequestBodyStream::QHttpServerRequestBodyStream(QObject *parent)
    : QObject(*new QHttpServerRequestBodyStreamPrivate, parent)
{
}

QHttpServerRequestBodyStream::QHttpServerRequestBodyStream(QObjectPrivate &dd, QObject *parent)
    : QObject(dd, parent)
{
}

/*!
    Returns the total expected size of the request body in bytes, or \c -1
    if the size is unknown (e.g., when no Content-Length header is present).

    \sa bytesReceived()
*/
qint64 QHttpServerRequestBodyStream::totalBytes() const
{
    Q_D(const QHttpServerRequestBodyStream);
    return d->totalBytes;
}

/*!
    Returns the number of body bytes received so far.

    \sa totalBytes()
*/
qint64 QHttpServerRequestBodyStream::bytesReceived() const
{
    Q_D(const QHttpServerRequestBodyStream);
    return d->bytesReceived;
}

/*!
    \fn void QHttpServerRequestBodyStream::dataReceived(const QByteArray &chunk)

    This signal is emitted whenever a new chunk of request body data
    arrives. The \a chunk contains the raw body bytes received in this
    invocation.

    Connections should use \c Qt::DirectConnection (the default when the
    receiver's context is the sender) or ensure that \a chunk is copied
    before the slot returns if a queued connection is used.
*/

/*!
    \fn void QHttpServerRequestBodyStream::finished()

    This signal is emitted when the entire request body has been received
    successfully. No further \l dataReceived signals will follow.

    //! [release-after-signal]
    After this signal has been emitted the HTTP server releases its
    reference to the stream object. Unless you keep a copy of the shared
    pointer alive (for example by capturing it), the stream object is
    destroyed shortly after, together with any connections that were
    established using it as their context object.
    //! [release-after-signal]
*/

/*!
    \fn void QHttpServerRequestBodyStream::errorOccurred(const QString &error)

    This signal is emitted when an error occurs during body reception, for
    example if the connection is closed before the body is complete or if
    the body exceeds the maximum allowed size. The \a error string
    describes the error condition. No further \l dataReceived signals will
    follow.

    \include qhttpserverrequestbodystream.cpp release-after-signal
*/

void QHttpServerRequestBodyStream::emitDataReceived(const QByteArray &chunk)
{
    Q_EMIT dataReceived(chunk);
}

void QHttpServerRequestBodyStream::emitFinished()
{
    Q_EMIT finished();
}

void QHttpServerRequestBodyStream::emitErrorOccurred(const QString &error)
{
    Q_EMIT errorOccurred(error);
}

void QHttpServerRequestBodyStream::setTotalBytes(qint64 total)
{
    Q_D(QHttpServerRequestBodyStream);
    d->totalBytes = total;
}

void QHttpServerRequestBodyStream::addBytesReceived(qint64 bytes)
{
    Q_D(QHttpServerRequestBodyStream);
    d->bytesReceived += bytes;
}

QT_END_NAMESPACE
