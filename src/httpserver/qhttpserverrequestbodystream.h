// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR GPL-3.0-only

#ifndef QHTTPSERVERREQUESTBODYSTREAM_H
#define QHTTPSERVERREQUESTBODYSTREAM_H

#include <QtHttpServer/qthttpserverglobal.h>
#include <QtCore/qobject.h>

QT_BEGIN_NAMESPACE

class QHttpServerRequestBodyStreamPrivate;
class QHttpServerHttp1ProtocolHandler;
class QHttpServerHttp2ProtocolHandler;

class Q_HTTPSERVER_EXPORT QHttpServerRequestBodyStream : public QObject
{
    Q_OBJECT
    Q_DECLARE_PRIVATE(QHttpServerRequestBodyStream)
    friend class QHttpServerHttp1ProtocolHandler;
    friend class QHttpServerHttp2ProtocolHandler;

public:
    explicit QHttpServerRequestBodyStream(QObject *parent = nullptr);
    ~QHttpServerRequestBodyStream() override = default;

    qint64 totalBytes() const;
    qint64 bytesReceived() const;

Q_SIGNALS:
    void dataReceived(const QByteArray &chunk);
    void finished();
    void errorOccurred(const QString &error);

protected:
    QHttpServerRequestBodyStream(QObjectPrivate &dd, QObject *parent = nullptr);

private:
    Q_DISABLE_COPY_MOVE(QHttpServerRequestBodyStream)

    void emitDataReceived(const QByteArray &chunk);
    void emitFinished();
    void emitErrorOccurred(const QString &error);
    void setTotalBytes(qint64 total);
    void addBytesReceived(qint64 bytes);
};

QT_END_NAMESPACE

#endif // QHTTPSERVERREQUESTBODYSTREAM_H
