// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR GPL-3.0-only

#include <QtHttpServer/qhttpserver.h>
#include <QtHttpServer/qhttpserverconfiguration.h>
#include <QtHttpServer/qhttpserverrequest.h>
#include <QtHttpServer/qhttpserverrequestbodystream.h>
#include <QtHttpServer/qhttpserverrouterrule.h>

#include <QtTest/qtest.h>
#include <QtTest/qsignalspy.h>

#include <QtCore/qurl.h>
#include <QtCore/qbytearray.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qfile.h>
#include <QtCore/qpointer.h>
#include <QtCore/qscopeguard.h>
#include <QtCore/qsemaphore.h>
#include <QtCore/qtimer.h>
#include <chrono>

#include <QtNetwork/qnetworkaccessmanager.h>
#include <QtNetwork/qnetworkreply.h>
#include <QtNetwork/qnetworkrequest.h>
#include <QtNetwork/qtcpserver.h>

#if QT_CONFIG(ssl)
#include <QtNetwork/qsslconfiguration.h>
#include <QtNetwork/qsslsocket.h>
#include <QtNetwork/qsslkey.h>
#include <QtNetwork/qsslserver.h>
#endif

#include <QtTest/private/qtesthelpers_p.h>

QT_BEGIN_NAMESPACE

using namespace std::chrono_literals;

#if QT_CONFIG(ssl)

static QByteArray loadTestDataFile(const QString &fileName)
{
    QFile file(QFINDTESTDATA(fileName));
    if (!file.open(QIODevice::ReadOnly)) {
        qFatal("Cannot open file %s: %s",
               qPrintable(file.fileName()), qPrintable(file.errorString()));
        return {};
    }
    return file.readAll();
}

#endif // QT_CONFIG(ssl)

class SequentialIODevice : public QIODevice
{
    Q_OBJECT

public:
    SequentialIODevice(const QByteArray &data, int times,
                       std::chrono::milliseconds readInterval)
        : message(data), times(times)
    {
        setOpenMode(QIODeviceBase::ReadOnly);
        timer = new QTimer(this);
        timer->callOnTimeout(this, &SequentialIODevice::onTimeout);
        timer->setSingleShot(false);
        timer->setInterval(readInterval);
        timer->start();
    }

    bool isSequential() const override { return true; }
    qint64 bytesAvailable() const override
    {
        return buffer.size() - readPos + QIODevice::bytesAvailable();
    }

protected:
    qint64 readData(char *data, qint64 maxSize) override
    {
        const qint64 length = qMin(maxSize, buffer.size() - readPos);
        if (length == 0)
            return finishedReading ? -1 : 0;

        memcpy(data, buffer.constData() + readPos, length);
        readPos += length;

        if (readPos == buffer.size()) {
            readPos = 0;
            buffer.clear();
        }

        return length;
    }

    qint64 writeData(const char *, qint64) override
    {
        return -1;
    }

private:
    void onTimeout()
    {
        // Do not queue additional unread data into the device buffer. That gives
        // QNetworkAccessManager a better chance to flush each chunk separately.
        if (times > 0 && buffer.isEmpty()) {
            buffer.append(message);
            emit readyRead();

            if (--times <= 0) {
                timer->stop();
                finishedReading = true;
                emit readChannelFinished();
            }
        }
    }

    QTimer *timer = nullptr;
    QByteArray message;
    QByteArray buffer;
    qint64 readPos = 0;
    int times = 0;
    bool finishedReading = false;
};

// Offers its data once and then neither yields more nor finishes, like a
// client that stalls midway through an upload
class StallingIODevice : public QIODevice
{
    Q_OBJECT

public:
    explicit StallingIODevice(const QByteArray &data)
        : data(data)
    {
        setOpenMode(QIODeviceBase::ReadOnly);
    }

    bool isSequential() const override { return true; }
    qint64 bytesAvailable() const override
    {
        return data.size() - readPos + QIODevice::bytesAvailable();
    }

protected:
    qint64 readData(char *dst, qint64 maxSize) override
    {
        const qint64 length = qMin(maxSize, data.size() - readPos);
        memcpy(dst, data.constData() + readPos, length);
        readPos += length;
        return length;
    }

    qint64 writeData(const char *, qint64) override
    {
        return -1;
    }

private:
    QByteArray data;
    qint64 readPos = 0;
};

class tst_QHttpServerStreaming final : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase_data();
    void initTestCase();
    void init();

    void basicStreaming();
    void immediateStreaming();
    void streamingWithSmallBody();
    void streamingMultipleChunks();
    void streamingProgress();
    void streamingFinishedBeforeResponse();
    void streamingErrorOnDisconnect();
    void streamingRequestIsStreaming();
    void nonStreamingRequestNotStreaming();
    void streamingConstRefBodyParam();
    void streamingMissingHandler();
    void streamingGetNotMatched();
    void streamingSignalsDisconnectedAfterDone();
    void streamingPipelinedRequestWaitsForResponder();
    void streamingBodyInactivityTimeout();

private:
    void sendPostAndWait(const QNetworkRequest &request,
                         const QByteArray &body,
                         int expectedStatus,
                         const QByteArray &expectedResponse);
    QByteArray sendPostDeviceAndRead(const QNetworkRequest &request,
                                     QIODevice *bodyDevice,
                                     qint64 bodySize,
                                     int expectedStatus);
    void sendPostDeviceAndWait(const QNetworkRequest &request,
                               QIODevice *bodyDevice,
                               qint64 bodySize,
                               int expectedStatus,
                               const QByteArray &expectedResponse);
    QNetworkRequest makePostRequest(const QString &path, bool useHttp2);

    QHttpServer httpserver;
    QString plainUrlBase;
    QString sslUrlBase;
    quint16 plainPort = 0;
    QNetworkAccessManager networkAccessManager;
};

static int chunkCountFromResponse(const QByteArray &response)
{
    constexpr QByteArrayView prefix = "chunks=";
    const qsizetype begin = response.indexOf(prefix);
    if (begin < 0)
        return -1;

    const qsizetype valueBegin = begin + prefix.size();
    const qsizetype valueEnd = response.indexOf(',', valueBegin);
    if (valueEnd < 0)
        return -1;

    bool ok = false;
    const int count = response.sliced(valueBegin, valueEnd - valueBegin).toInt(&ok);
    return ok ? count : -1;
}

void tst_QHttpServerStreaming::initTestCase_data()
{
    QTest::addColumn<bool>("useSsl");
    QTest::addColumn<bool>("useHttp2");

    QTest::newRow("http/1.1") << false << false;

#if QT_CONFIG(ssl)
    if (QSslSocket::supportsSsl()) {
        QTest::newRow("https/1.1") << true << false;
        if (QSslSocket::supportedFeatures().contains(QSsl::SupportedFeature::ServerSideAlpn))
            QTest::newRow("http/2") << true << true;
    }
#endif
}

void tst_QHttpServerStreaming::initTestCase()
{
    httpserver.route("/immediate", QHttpServerRequest::Method::Post,
                              [](const QHttpServerRequest &,
                                 std::shared_ptr<QHttpServerRequestBodyStream>,
                                 QHttpServerResponder &&responder) {
        responder.write("immediate response", "text/plain");
    });

    httpserver.route("/echo", QHttpServerRequest::Method::Post,
                              [](const QHttpServerRequest &,
                                 std::shared_ptr<QHttpServerRequestBodyStream> body,
                                 QHttpServerResponder &&responder) {
        auto responderPtr = std::make_shared<QHttpServerResponder>(std::move(responder));
        auto collected = std::make_shared<QByteArray>();
        auto chunkCount = std::make_shared<int>(0);

        QObject::connect(body.get(), &QHttpServerRequestBodyStream::dataReceived,
                         body.get(),
                         [collected, chunkCount](const QByteArray &chunk) {
                              collected->append(chunk);
                              ++*chunkCount;
                          });

        QObject::connect(body.get(), &QHttpServerRequestBodyStream::finished,
                         body.get(),
                         [responderPtr, collected, chunkCount]() {
                             QByteArray response = QString("chunks=%1,body=%2")
                                                       .arg(*chunkCount)
                                                       .arg(QString::fromUtf8(*collected))
                                                       .toUtf8();
                             responderPtr->write(response, "text/plain");
                          });
    });

    httpserver.route("/echo-constref", QHttpServerRequest::Method::Post,
                     [](const QHttpServerRequest &,
                        const std::shared_ptr<QHttpServerRequestBodyStream> &body,
                        QHttpServerResponder &&responder) {
        auto responderPtr = std::make_shared<QHttpServerResponder>(std::move(responder));
        auto collected = std::make_shared<QByteArray>();

        QObject::connect(body.get(), &QHttpServerRequestBodyStream::dataReceived,
                         body.get(),
                         [collected](const QByteArray &chunk) {
                             collected->append(chunk);
                         });

        QObject::connect(body.get(), &QHttpServerRequestBodyStream::finished,
                         body.get(),
                         [responderPtr, collected]() {
                             responderPtr->write("body=" + *collected, "text/plain");
                         });
    });

    httpserver.route("/progress", QHttpServerRequest::Method::Post,
                              [](const QHttpServerRequest &,
                                 std::shared_ptr<QHttpServerRequestBodyStream> body,
                                 QHttpServerResponder &&responder) {
        auto responderPtr = std::make_shared<QHttpServerResponder>(std::move(responder));
        auto collected = std::make_shared<QByteArray>();
        auto receivedBytes = std::make_shared<qint64>(0);
        auto chunkCount = std::make_shared<int>(0);
        const qint64 totalBytes = body->totalBytes();

        QObject::connect(body.get(), &QHttpServerRequestBodyStream::dataReceived,
                         body.get(),
                          [collected, receivedBytes, chunkCount](const QByteArray &chunk) {
                             collected->append(chunk);
                             *receivedBytes += chunk.size();
                             ++*chunkCount;
                         });

        QObject::connect(body.get(), &QHttpServerRequestBodyStream::finished,
                         body.get(),
                         [responderPtr, collected, receivedBytes, totalBytes, chunkCount]() {
                             QByteArray response = QString("total=%1,received=%2,chunks=%3,body=%4")
                                                       .arg(totalBytes)
                                                       .arg(*receivedBytes)
                                                       .arg(*chunkCount)
                                                       .arg(QString::fromUtf8(*collected))
                                                       .toUtf8();
                             responderPtr->write(response, "text/plain");
                         });
    });

    httpserver.route("/status-check", QHttpServerRequest::Method::Post,
                              [](const QHttpServerRequest &request,
                                 std::shared_ptr<QHttpServerRequestBodyStream> body,
                                 QHttpServerResponder &&responder) {
        bool isStreaming = request.isStreaming();
        QByteArray response = QString("isStreaming=%1")
                                  .arg(isStreaming ? "true" : "false")
                                  .toUtf8();

        auto responderPtr = std::make_shared<QHttpServerResponder>(std::move(responder));

        QObject::connect(body.get(), &QHttpServerRequestBodyStream::finished,
                         body.get(),
                         [responderPtr, response]() {
                             responderPtr->write(response, "text/plain");
                         });
    });

    httpserver.route("/normal-post", QHttpServerRequest::Method::Post,
                     [](const QHttpServerRequest &request) {
        bool isStreaming = request.isStreaming();
        return QString("isStreaming=%1,body=%2")
                .arg(isStreaming ? "true" : "false")
                .arg(QString::fromUtf8(request.body()));
    });

    auto tcpserver = std::make_unique<QTcpServer>();
    QVERIFY2(tcpserver->listen(), "HTTP server listen failed");
    quint16 port = tcpserver->serverPort();
    QVERIFY2(httpserver.bind(tcpserver.release()), "HTTP server bind failed");

    plainPort = port;
    plainUrlBase = QStringLiteral("http://localhost:%1%2").arg(port);

#if QT_CONFIG(ssl)
    if (QSslSocket::supportsSsl()) {
        const QByteArray keyData = loadTestDataFile("certs/test-server.key");
        const QByteArray certData = loadTestDataFile("certs/test-server.crt");
        const QSslKey sslKey(keyData, QSsl::Rsa);
        const QSslCertificate sslCert(certData, QSsl::Pem);

        auto sslserver = std::make_unique<QSslServer>();
        QSslConfiguration serverConfig = QSslConfiguration::defaultConfiguration();
        serverConfig.setLocalCertificate(sslCert);
        serverConfig.setPrivateKey(sslKey);
        serverConfig.setAllowedNextProtocols({QSslConfiguration::ALPNProtocolHTTP2});
        sslserver->setSslConfiguration(serverConfig);
        QVERIFY2(sslserver->listen(), "HTTPS server listen failed");
        port = sslserver->serverPort();
        QVERIFY2(httpserver.bind(sslserver.release()), "HTTPS server bind failed");

        sslUrlBase = QStringLiteral("https://localhost:%1%2").arg(port);

        const QList<QSslError> expectedSslErrors = {
            QSslError(QSslError::SelfSignedCertificate, sslCert),
            QSslError(QSslError::CertificateUntrusted, sslCert),
            QSslError(QSslError::HostNameMismatch, sslCert),
        };

        connect(&networkAccessManager, &QNetworkAccessManager::sslErrors, this,
                [expectedSslErrors](QNetworkReply *reply, const QList<QSslError> &errors) {
                    for (const auto &error : errors) {
                        if (!expectedSslErrors.contains(error)) {
                            qCritical() << "Got unexpected ssl error:" << error
                                        << error.certificate();
                        }
                    }
                    reply->ignoreSslErrors(expectedSslErrors);
                });
    }
#endif
}

void tst_QHttpServerStreaming::init()
{
#if QT_CONFIG(ssl)
    QFETCH_GLOBAL(const bool, useSsl);
    if (useSsl && QTestPrivate::isSecureTransportBlockingTest())
        QSKIP("SslServer is blocking the test execution while trying to access the login keychain");
#endif
    networkAccessManager.clearConnectionCache();
}

QNetworkRequest tst_QHttpServerStreaming::makePostRequest(const QString &path,
                                                           bool useHttp2)
{
    QFETCH_GLOBAL(bool, useSsl);
    QString urlBase = useSsl ? sslUrlBase : plainUrlBase;

    QNetworkRequest request(QUrl{urlBase.arg(path)});
    request.setHeader(QNetworkRequest::ContentTypeHeader, "text/plain");
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, useHttp2);
    return request;
}

void tst_QHttpServerStreaming::sendPostAndWait(const QNetworkRequest &request,
                                               const QByteArray &body,
                                               int expectedStatus,
                                               const QByteArray &expectedResponse)
{
    std::unique_ptr<QNetworkReply> reply(networkAccessManager.post(request, body));

    QTRY_VERIFY(reply->isFinished());

    QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(),
             expectedStatus);

    if (expectedResponse.isEmpty())
        return;

    QCOMPARE(reply->readAll(), expectedResponse);
}

QByteArray tst_QHttpServerStreaming::sendPostDeviceAndRead(const QNetworkRequest &request,
                                                           QIODevice *bodyDevice,
                                                           qint64 bodySize,
                                                           int expectedStatus)
{
    std::unique_ptr<QIODevice> ownedDevice(bodyDevice);
    QNetworkRequest deviceRequest(request);
    deviceRequest.setHeader(QNetworkRequest::ContentLengthHeader, bodySize);
    // Send the device's data as it becomes available rather than buffered
    // until the device is finished, like a client uploading a file does
    deviceRequest.setAttribute(QNetworkRequest::DoNotBufferUploadDataAttribute, true);

    std::unique_ptr<QNetworkReply> reply(networkAccessManager.post(deviceRequest,
                                                                   ownedDevice.get()));

    QElapsedTimer timer;
    timer.start();
    while (!reply->isFinished() && timer.elapsed() < 30000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);

    if (!reply->isFinished())
        return QByteArray();

    if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != expectedStatus)
        return QByteArray();

    return reply->readAll();
}

void tst_QHttpServerStreaming::sendPostDeviceAndWait(const QNetworkRequest &request,
                                                     QIODevice *bodyDevice,
                                                     qint64 bodySize,
                                                     int expectedStatus,
                                                     const QByteArray &expectedResponse)
{
    const QByteArray response = sendPostDeviceAndRead(request, bodyDevice, bodySize,
                                                      expectedStatus);
    if (!expectedResponse.isEmpty())
        QCOMPARE(response, expectedResponse);
}

void tst_QHttpServerStreaming::immediateStreaming()
{
    QFETCH_GLOBAL(bool, useHttp2);
    sendPostAndWait(makePostRequest("/immediate", useHttp2),
                    "test body", 200, "immediate response");
}

void tst_QHttpServerStreaming::basicStreaming()
{
    QFETCH_GLOBAL(bool, useHttp2);
    sendPostAndWait(makePostRequest("/echo", useHttp2),
                    "Hello, streaming world!", 200,
                    "chunks=1,body=Hello, streaming world!");
}

void tst_QHttpServerStreaming::streamingWithSmallBody()
{
    QFETCH_GLOBAL(bool, useHttp2);
    sendPostAndWait(makePostRequest("/echo", useHttp2), "x", 200,
                    "chunks=1,body=x");
}

void tst_QHttpServerStreaming::streamingMultipleChunks()
{
    QFETCH_GLOBAL(bool, useHttp2);
    static constexpr std::chrono::milliseconds interval(700);
    const QByteArray slowChunk(4096, 'S');
    const QByteArray slowBody = slowChunk.repeated(4);
    auto device = new SequentialIODevice(slowChunk, 4, interval);
    const QByteArray response = sendPostDeviceAndRead(makePostRequest("/echo", useHttp2),
                                                      device, slowBody.size(), 200);

    QVERIFY(!response.isEmpty());
    QVERIFY(response.startsWith("chunks="));
    QVERIFY(response.endsWith(slowBody));
    QVERIFY2(chunkCountFromResponse(response) > 1,
             qPrintable(QString::fromLatin1("Unexpected response: %1")
                                .arg(QString::fromUtf8(response.left(64)))));
}

void tst_QHttpServerStreaming::streamingProgress()
{
    QFETCH_GLOBAL(bool, useHttp2);
    static constexpr std::chrono::milliseconds interval(700);
    const QByteArray slowChunk(4096, 'P');
    const QByteArray slowBody = slowChunk.repeated(4);
    auto device = new SequentialIODevice(slowChunk, 4, interval);
    const QByteArray response = sendPostDeviceAndRead(makePostRequest("/progress", useHttp2),
                                                      device, slowBody.size(), 200);

    QVERIFY(!response.isEmpty());
    QVERIFY(chunkCountFromResponse(response) > 1);
    QVERIFY(response.startsWith(
            QByteArray("total=") + QByteArray::number(slowBody.size())
            + ",received=" + QByteArray::number(slowBody.size()) + ",chunks="));
    QVERIFY(response.endsWith(slowBody));
}

void tst_QHttpServerStreaming::streamingFinishedBeforeResponse()
{
    QFETCH_GLOBAL(bool, useHttp2);
    sendPostAndWait(makePostRequest("/echo", useHttp2),
                    "test finished signal", 200,
                    "chunks=1,body=test finished signal");
}

void tst_QHttpServerStreaming::streamingErrorOnDisconnect()
{
    QFETCH_GLOBAL(bool, useSsl);
    QFETCH_GLOBAL(bool, useHttp2);
    if (useSsl || useHttp2)
        QSKIP("Raw TCP disconnect test only applies to HTTP/1.1 without TLS");

    auto errorOccurred = std::make_shared<bool>(false);
    auto handlerInvoked = std::make_shared<bool>(false);

    httpserver.route("/disconnect-check", QHttpServerRequest::Method::Post,
                              [errorOccurred, handlerInvoked](const QHttpServerRequest &,
                                              std::shared_ptr<QHttpServerRequestBodyStream> body,
                                              QHttpServerResponder &&responder) {
        *handlerInvoked = true;
        auto responderPtr = std::make_shared<QHttpServerResponder>(std::move(responder));

        QObject::connect(body.get(), &QHttpServerRequestBodyStream::errorOccurred,
                         body.get(),
                         [errorOccurred, responderPtr](const QString &error) {
                             QVERIFY(!error.isEmpty());
                             *errorOccurred = true;
                             responderPtr->write("disconnect-error", "text/plain");
                         });
    });

    auto tcpSocket = new QTcpSocket(this);
    tcpSocket->connectToHost(QHostAddress::LocalHost, plainPort);
    QVERIFY(tcpSocket->waitForConnected(5000));

    QByteArray httpRequest =
            "POST /disconnect-check HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Content-Length: 1000\r\n"
            "Content-Type: text/plain\r\n"
            "\r\n"
            "partial";
    tcpSocket->write(httpRequest);
    tcpSocket->waitForBytesWritten(5000);

    QTRY_VERIFY(*handlerInvoked);
    tcpSocket->abort();
    QTRY_VERIFY(*errorOccurred);
}

void tst_QHttpServerStreaming::streamingRequestIsStreaming()
{
    QFETCH_GLOBAL(bool, useHttp2);
    QByteArray expectedResponse = "isStreaming=true";
    sendPostAndWait(makePostRequest("/status-check", useHttp2),
                    "check streaming status", 200, expectedResponse);
}

void tst_QHttpServerStreaming::nonStreamingRequestNotStreaming()
{
    QFETCH_GLOBAL(bool, useHttp2);
    QByteArray expectedResponse = "isStreaming=false,body=normal body";
    sendPostAndWait(makePostRequest("/normal-post", useHttp2),
                    "normal body", 200, expectedResponse);
}

void tst_QHttpServerStreaming::streamingConstRefBodyParam()
{
    QFETCH_GLOBAL(bool, useHttp2);
    sendPostAndWait(makePostRequest("/echo-constref", useHttp2),
                    "const-ref body", 200, "body=const-ref body");
}

void tst_QHttpServerStreaming::streamingMissingHandler()
{
    QFETCH_GLOBAL(bool, useHttp2);
    sendPostAndWait(makePostRequest("/nonexistent", useHttp2),
                    "body", 404, QByteArray());
}

void tst_QHttpServerStreaming::streamingGetNotMatched()
{
    QFETCH_GLOBAL(bool, useSsl);
    QFETCH_GLOBAL(bool, useHttp2);
    QString urlBase = useSsl ? sslUrlBase : plainUrlBase;

    QNetworkRequest request(QUrl{urlBase.arg("/echo")});
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, useHttp2);

    std::unique_ptr<QNetworkReply> reply(networkAccessManager.get(request));

    QTRY_VERIFY(reply->isFinished());

    QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 404);
}

void tst_QHttpServerStreaming::streamingSignalsDisconnectedAfterDone()
{
    QFETCH_GLOBAL(bool, useHttp2);
    QFETCH_GLOBAL(bool, useSsl);

    const QString path = QString("/verify-disconnect-%1-%2")
                                 .arg(useSsl ? 1 : 0)
                                 .arg(useHttp2 ? 1 : 0);

    auto helperPointer = std::make_shared<QPointer<QObject>>();

    httpserver.route(path, QHttpServerRequest::Method::Post,
                              [helperPointer](const QHttpServerRequest &,
                                  std::shared_ptr<QHttpServerRequestBodyStream> body,
                                  QHttpServerResponder &&responder) {
        auto responderPtr = std::make_shared<QHttpServerResponder>(std::move(responder));
        auto helper = new QObject(body.get());
        *helperPointer = helper;

        QObject::connect(body.get(), &QHttpServerRequestBodyStream::dataReceived,
                         helper,
                          [](const QByteArray &) {});

        QObject::connect(body.get(), &QHttpServerRequestBodyStream::finished,
                         body.get(),
                         [responderPtr]() {
                             responderPtr->write("ok", "text/plain");
                         });
    });

    auto device = new SequentialIODevice("slow", 4, 50ms);
    sendPostDeviceAndWait(makePostRequest(path, useHttp2), device, 16, 200,
                          "ok");

    if (QTest::currentTestResolved())
        return;

    networkAccessManager.clearConnectionCache();
    QCoreApplication::processEvents();
    QTRY_VERIFY(helperPointer->isNull());
}

void tst_QHttpServerStreaming::streamingPipelinedRequestWaitsForResponder()
{
    QFETCH_GLOBAL(bool, useSsl);
    QFETCH_GLOBAL(bool, useHttp2);
    if (useSsl || useHttp2)
        QSKIP("Raw TCP pipelining test only applies to HTTP/1.1 without TLS");

    // Respond to the streaming request only after returning to the event
    // loop, i.e. while its responder outlives the body stream's finished().
    auto handlerInvoked = std::make_shared<bool>(false);
    httpserver.route("/stream-then-delay", QHttpServerRequest::Method::Post,
                     [handlerInvoked](const QHttpServerRequest &,
                        const std::shared_ptr<QHttpServerRequestBodyStream> &body,
                        QHttpServerResponder &&responder) {
         *handlerInvoked = true;
         auto responderPtr = std::make_shared<QHttpServerResponder>(std::move(responder));
         QObject::connect(body.get(), &QHttpServerRequestBodyStream::finished, body.get(),
                          [responderPtr]() {
                              QTimer::singleShot(100, [responderPtr]() {
                                  responderPtr->write("first", "text/plain");
                              });
                          });
     });

    httpserver.route("/after", QHttpServerRequest::Method::Get,
                     [](const QHttpServerRequest &,
                        QHttpServerResponder &&responder) {
                         responder.write("second", "text/plain");
                     });

    auto tcpSocket = new QTcpSocket(this);
    tcpSocket->connectToHost(QHostAddress::LocalHost, plainPort);
    QVERIFY(tcpSocket->waitForConnected(5000));

    // Send the headers alone first, so that the body is received by a later
    // readyRead() than the headers, and wait until the server has dispatched
    // the request to the handler.
    tcpSocket->write("POST /stream-then-delay HTTP/1.1\r\n"
                     "Host: localhost\r\n"
                     "Content-Length: 5\r\n"
                     "\r\n");
    QVERIFY(tcpSocket->waitForBytesWritten(5000));
    QTRY_VERIFY_WITH_TIMEOUT(*handlerInvoked, 5000);

    // Now the body, with the next request pipelined right behind it
    tcpSocket->write("hello"
                     "GET /after HTTP/1.1\r\n"
                     "Host: localhost\r\n"
                     "\r\n");
    QVERIFY(tcpSocket->waitForBytesWritten(5000));

    QByteArray received;
    QElapsedTimer timer;
    timer.start();
    while (!received.contains("second") && timer.elapsed() < 5000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        received += tcpSocket->readAll();
    }

    QVERIFY2(received.contains("first"), qPrintable(received));
    QVERIFY2(received.contains("second"), qPrintable(received));
    QVERIFY2(received.indexOf("first") < received.indexOf("second"),
             "A request pipelined after a streaming request must not be handled "
             "before the streaming request has been responded to");
    delete tcpSocket;
}

void tst_QHttpServerStreaming::streamingBodyInactivityTimeout()
{
    QFETCH_GLOBAL(bool, useSsl);
    QFETCH_GLOBAL(bool, useHttp2);
    if (useSsl && !useHttp2)
        QSKIP("The HTTP/1.1 handler applies the timeout alike with and without TLS; "
              "HTTP/2 has a handler of its own");

    // While a streaming request body is being received, the keep-alive timeout
    // limits the client's inactivity, as it does for any other partially
    // received body: a client that keeps sending must not be cut off, however
    // long the upload takes, but one that stops sending must be. With a 1
    // second timeout, the server checks every 5 seconds.
    const QHttpServerConfiguration originalConfig = httpserver.configuration();
    const auto restoreConfig = qScopeGuard([this, originalConfig] {
        httpserver.setConfiguration(originalConfig);
    });
    QHttpServerConfiguration config = originalConfig;
    config.setKeepAliveTimeout(1s);
    httpserver.setConfiguration(config);

    // A slow but steady upload, spanning at least one check
    {
        constexpr int chunkCount = 20;
        const QByteArray chunk(256, 'S');
        auto device = new SequentialIODevice(chunk, chunkCount, 300ms);
        const QByteArray response = sendPostDeviceAndRead(makePostRequest("/echo", useHttp2),
                                                          device, chunk.size() * chunkCount,
                                                          200);
        QVERIFY2(response.endsWith(chunk.repeated(chunkCount)), qPrintable(response));
        QVERIFY(chunkCountFromResponse(response) > 1);
    }

    // A client that stops sending is cut off once the timeout has elapsed:
    // its request fails and the stream reports the error
    {
        const QString path = QString("/stall-check-%1").arg(useHttp2 ? 2 : 1);
        auto handlerInvoked = std::make_shared<bool>(false);
        auto error = std::make_shared<QString>();
        httpserver.route(path, QHttpServerRequest::Method::Post,
                        [handlerInvoked, error](const QHttpServerRequest &,
                           std::shared_ptr<QHttpServerRequestBodyStream> body,
                           QHttpServerResponder &&responder) {
            *handlerInvoked = true;
            // Keep the responder alive, like a handler that responds once the
            // body is complete would
            auto responderPtr = std::make_shared<QHttpServerResponder>(std::move(responder));
            QObject::connect(body.get(), &QHttpServerRequestBodyStream::errorOccurred,
                             body.get(),
                             [error, responderPtr](const QString &message) {
                                 *error = message;
                             });
        });

        QNetworkRequest request = makePostRequest(path, useHttp2);
        request.setHeader(QNetworkRequest::ContentLengthHeader, 1000);
        request.setAttribute(QNetworkRequest::DoNotBufferUploadDataAttribute, true);
        std::unique_ptr<QIODevice> device(new StallingIODevice("partial"));
        std::unique_ptr<QNetworkReply> reply(networkAccessManager.post(request, device.get()));

        // Not before the timeout has elapsed, but within the next check
        QElapsedTimer timer;
        timer.start();
        QTRY_VERIFY_WITH_TIMEOUT(*handlerInvoked, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!error->isEmpty(), 10000);
        QVERIFY2(timer.elapsed() >= 1000,
                 "The stalled upload was cut off before the keep-alive timeout elapsed");
        QTRY_VERIFY(reply->isFinished());
        QVERIFY(reply->error() != QNetworkReply::NoError);
    }
}

QT_END_NAMESPACE

QTEST_MAIN(tst_QHttpServerStreaming)

#include "tst_qhttpserverstreaming.moc"
