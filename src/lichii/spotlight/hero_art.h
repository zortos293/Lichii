// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <QCache>
#include <QColor>
#include <QHash>
#include <QImage>
#include <QList>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QThreadPool>

#include "common/common_types.h"

class QPainter;
class QPixmap;
class QRectF;

namespace IiDB {
class Client;
}

namespace Spotlight {

// Wide art for the launcher hero and the loading screen: a SteamGridDB hero, else the widest iiDB
// box art, cached under <user>/artwork/hero. Each game is looked up at most once, in the
// background and only with an API key. A game no source has art for gets a marker naming the
// sources searched, so it is asked again only when a key for another source is added.
class HeroArt final : public QObject {
    Q_OBJECT

public:
    static HeroArt& Instance();

    // Null while the art loads and for a game without art.
    QImage Image(u64 program_id) const;
    void Request(u64 program_id, const QString& title);
    // A banner the user picked for this game; replaces any found online. False if not saved.
    bool SetCustom(u64 program_id, const QImage& image);
    // Forgets the game's banner so it is looked up again.
    void ClearCustom(u64 program_id);
    // Where the game's banner is kept on disk.
    static QString Path(u64 program_id);
    // The game's banner read from disk, chosen as the lookup chooses it: the picked one, else the
    // one found online. Null if neither can be read.
    static QImage Saved(u64 program_id);

    // Draws art sharp into bounds: wide art covers them, narrower art fills their height on the
    // right and fades out to the left.
    static void Paint(QPainter& painter, const QRectF& bounds, const QImage& image);
    // The same with the window colour given, for painting off the GUI thread.
    static void Paint(QPainter& painter, const QRectF& bounds, const QImage& image,
                      const QColor& window);
    // A faint average colour of the icon, for a game without art.
    static QColor Tint(const QPixmap& icon);

signals:
    void Ready(u64 program_id);

private:
    struct Lookup {
        u64 program_id;
        QString title;
        u64 generation = 0; // The game's generation when the lookup started.
    };

    explicit HeroArt(QObject* parent);
    ~HeroArt() override;

    void StartNext();
    void SearchIiDB(const Lookup& lookup, QStringList searched, bool failed);
    // `stored`: the lookup saved `image` as the game's banner found online.
    void Finish(const Lookup& lookup, const QImage& image, const QStringList& searched,
                bool failed, bool stored = false);

    QCache<u64, QImage> images;
    QSet<u64> pending;
    QSet<u64> without_art;
    // Counts each game's banner changes by the user: a lookup started before one is stale.
    QHash<u64, u64> generations;
    QList<Lookup> queue;
    bool running = false;
    std::shared_ptr<std::atomic_bool> cancel{std::make_shared<std::atomic_bool>(false)};
    QThreadPool pool;
    std::unique_ptr<IiDB::Client> iidb;
};

} // namespace Spotlight
