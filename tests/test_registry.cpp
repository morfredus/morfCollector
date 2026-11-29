/*
 * morfCollector - le registre des sources survit a un redemarrage.
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfcollector/Collector.h"
#include "morfcollector/ObjectStore.h"

#include <QCoreApplication>
#include <QJsonObject>
#include <QJsonArray>
#include <QTemporaryDir>
#include <cstdio>

using namespace morfcollector;

static int g_failed = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("ECHEC ligne %d : %s\n", __LINE__, #cond); ++g_failed; } } while (0)

static QJsonObject manifest(qint64 revision) {
    return QJsonObject{
        {"proto", "morfcollect/1"},
        {"provider", QJsonObject{ {"app", "T"}, {"instance", "T@h"} }},
        {"manifest_generation", "gen-1"},
        {"revision", static_cast<double>(revision)},
        {"sources", QJsonArray{ QJsonObject{
            {"source_id", "s1"}, {"label", "S1"},
            {"connector", QJsonObject{ {"name", "fs"}, {"version", 1} }},
            {"params", QJsonObject{ {"dir", "/x"} }},
            {"schedule", QJsonObject{ {"daily_at", "02:00"} }},
        } }},
    };
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QTemporaryDir tmp;
    const QString data = tmp.filePath("data"), vault = tmp.filePath("vault");

    {
        Collector c(data, vault, {});
        int code = 0; QJsonObject body;
        c.applyManifest(manifest(3), code, body);
        CHECK(code == 200);
        CHECK(c.suspend("s1"));
    }
    {
        // "Redemarrage" : un nouveau Collector sur les memes dossiers.
        Collector c(data, vault, {});
        QJsonObject d;
        CHECK(c.sourceDetail("s1", d));
        CHECK(d.value("admin_state").toString() == "suspended");   // override conserve
        QJsonObject st;
        CHECK(c.manifestState("T@h", st));
        CHECK(st.value("revision").toDouble() == 3);
        // Un rejeu de la meme revision reste ignore (pas de regression).
        int code = 0; QJsonObject body;
        c.applyManifest(manifest(3), code, body);
        CHECK(code == 409);
        CHECK(c.resume("s1"));
    }
    {
        Collector c(data, vault, {});
        QJsonObject d;
        CHECK(c.sourceDetail("s1", d));
        CHECK(d.value("admin_state").toString() == "active");
    }
    {
        // Accuse de reception : persiste, et une recollecte du meme nom le remet a zero.
        ObjectStore st(tmp.filePath("store"));
        st.init();
        bool ok = false;
        const CollectedObject o = st.put("src", "a.json", "v1", "2026-11-29", ok);
        CHECK(ok && !o.toJson().value("consumed").toBool());
        CHECK(st.markConsumed(o.objectId, "SiteWatch"));
        CHECK(!st.markConsumed("inconnu", "SiteWatch"));
        ObjectStore again(tmp.filePath("store"));
        again.init();
        CHECK(again.objectsOf("src").first().toJson().value("consumed").toBool());
        CHECK(again.objectsOf("src").first().consumedBy == "SiteWatch");
        again.put("src", "a.json", "v2", "2026-11-29", ok);   // meme nom : nouvel etat
        CHECK(!again.objectsOf("src").first().toJson().value("consumed").toBool());
    }
    std::printf(g_failed ? "%d echec(s)\n" : "OK\n", g_failed);
    return g_failed ? 1 : 0;
}
