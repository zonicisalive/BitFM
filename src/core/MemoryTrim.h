#pragma once

#include <QCoreApplication>
#include <QTimer>
#include <malloc.h>

// glibc keeps freed memory for later use, which leaves a file manager as large as the biggest
// folder it ever showed. These two keep it as large as what it shows now.
namespace MemoryTrim {

// Call first thing in main(): few heaps for the worker threads, and big buffers (images, long
// listings) in mappings of their own that go back to the system the moment they are freed.
inline void setup() {
#ifdef __GLIBC__
    mallopt(M_ARENA_MAX, 2);
    mallopt(M_MMAP_THRESHOLD, 256 * 1024);
#endif
}

// Hands back what is unused, once things have settled. Call on the GUI thread.
inline void soon() {
#ifdef __GLIBC__
    static QTimer *timer = [] {
        auto *t = new QTimer(qApp);
        t->setSingleShot(true);
        t->setInterval(1000);
        QObject::connect(t, &QTimer::timeout, t, [] { malloc_trim(0); });
        return t;
    }();
    timer->start();
#endif
}

} // namespace MemoryTrim
