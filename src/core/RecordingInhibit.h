#pragma once
#include <QString>

namespace putgd {
// Keeps the desktop from blanking or locking while a screen recording runs (#4604).
class RecordingInhibit {
public:
    virtual ~RecordingInhibit() = default;
    virtual void acquire(const QString& reason) = 0;
    virtual void release() = 0;
};
}
