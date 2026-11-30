#include "X11WindowList.h"

// Windows has no X11 session, so every enumeration answer is empty and the id
// helpers stay pure. The header and these two helpers are shared, which is why
// the callers need no #ifdef of their own.

bool X11WindowList::isAvailable()
{
    return false;
}

QVector<X11WindowInfo> X11WindowList::windows()
{
    return {};
}

X11WindowInfo X11WindowList::recentWindow()
{
    return {};
}

X11WindowInfo X11WindowList::window(unsigned long)
{
    return {};
}

bool X11WindowList::isAlive(unsigned long)
{
    return false;
}

QString X11WindowList::idString(unsigned long id)
{
    return QStringLiteral("0x%1").arg(id, 0, 16);
}

unsigned long X11WindowList::idFromString(const QString &id, bool *ok)
{
    bool parsed = false;
    const unsigned long value = id.trimmed().toULong(&parsed, 0);
    if (ok)
        *ok = parsed;
    return parsed ? value : 0;
}
