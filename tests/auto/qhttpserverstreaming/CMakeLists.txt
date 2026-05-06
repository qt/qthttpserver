# Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
# SPDX-License-Identifier: BSD-3-Clause

#####################################################################
## tst_qhttpserverstreaming Test:
#####################################################################

qt_internal_add_test(tst_qhttpserverstreaming
    SOURCES
        tst_qhttpserverstreaming.cpp
    LIBRARIES
        Qt::HttpServer
        Qt::TestPrivate
    TESTDATA
        certs/test-server.key
        certs/test-server.crt
)
