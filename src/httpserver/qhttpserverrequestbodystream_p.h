// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR GPL-3.0-only

#ifndef QHTTPSERVERREQUESTBODYSTREAM_P_H
#define QHTTPSERVERREQUESTBODYSTREAM_P_H

//
//  W A R N I N G
//  -------------
//
// This file is not part of the Qt API.  It exists for the convenience
// of QHttpServer. This header file may change from version to
// version without notice, or even be removed.
//
// We mean it.
//

#include <QtHttpServer/qhttpserverrequestbodystream.h>
#include <private/qobject_p.h>

QT_BEGIN_NAMESPACE

class QHttpServerRequestBodyStreamPrivate : public QObjectPrivate
{
    Q_DECLARE_PUBLIC(QHttpServerRequestBodyStream)
public:
    QHttpServerRequestBodyStreamPrivate() = default;

    qint64 totalBytes = -1;
    qint64 bytesReceived = 0;
};

QT_END_NAMESPACE

#endif // QHTTPSERVERREQUESTBODYSTREAM_P_H
