/*
 * morfCollector
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfcollector/Collector.h"
#include "morfcollector/Manifest.h"
#include "morfcollector/IConnector.h"
#include "morfcollector/FsConnector.h"
#include "morfcollector/GitHubTrafficConnector.h"
#ifdef MORFCOLLECTOR_HAVE_SFTP
#  include "morfcollector/SftpConnector.h"
#endif

#include <QTimer>
#include <QDateTime>
#include <QTime>
#include <QtConcurrent/QtConcurrent>
#include <QFuture>
#include <QFutureWatcher>
#include <QSet>
#include <QDir>
#include <QSaveFile>
#include <QJsonDocument>
#include <QDebug>
#include <QHash>
#include <utility>

namespace morfcollector {

namespace {
constexpr int kSchedulerTickMs = 30000;   // cadence de verification des echeances

OperationalState opStateFor(IConnector::Outcome o) {
    switch (o) {
        case IConnector::Outcome::AuthFailed:  return OperationalState::AuthFailed;
        case IConnector::Outcome::Unreachable: return OperationalState::Unreachable;
        case IConnector::Outcome::Error:       return OperationalState::Error;
        case IConnector::Outcome::Ok:          return OperationalState::Idle;
    }
    return OperationalState::Error;
}

// Un objet recupere par le thread de travail, en attente d'ecriture (le commit
// dans l'ObjectStore se fait sur le thread principal).
struct Fetched {
    QString    name;
    QByteArray bytes;
    QString    period;
};

// Resultat complet d'un travail de collecte, renvoye au thread principal.
struct CollectResult {
    IConnector::Outcome outcome = IConnector::Outcome::Error;
    QString             error;
    QVector<Fetched>    items;
};

// Travail EXECUTE SUR LE THREAD DE TRAVAIL. Ne touche NI l'ObjectStore NI les
// Source : uniquement le connecteur (stateless) et des donnees copiees. Le
// connecteur est stateless, donc appelable en parallele pour des sources
// differentes.
CollectResult runJob(IConnector* connector, const QJsonObject& params,
                     const QJsonObject& creds, const QHash<QString, qint64>& knownSizes) {
    CollectResult r;
    QVector<IConnector::RemoteItem> items;
    QString error;

    r.outcome = connector->list(params, creds, items, error);
    if (r.outcome != IConnector::Outcome::Ok) { r.error = error; return r; }

    for (const IConnector::RemoteItem& item : items) {
        // Detection du changement par la TAILLE (les .gz surveilles sont
        // append-only, cf. CONTRAT.md). `list` fournit la taille distante via un
        // simple stat, sans transfert :
        //   - nom inconnu               -> nouveau fichier, on recupere ;
        //   - taille distante == stockee -> inchange, rien a faire ;
        //   - taille distante != stockee -> grossi (nouvelles donnees), ou tronque
        //                                   /remplace/rotation -> on recupere tout.
        // Une taille distante inconnue (-1) ne permet pas de trancher : on recupere.
        const auto it = knownSizes.constFind(item.name);
        if (it != knownSizes.constEnd() && item.size >= 0 && item.size == it.value())
            continue;
        // Un fichier connu ABSENT de la liste n'est pas traite ici : on ne le
        // supprime pas (son etat conserve reste disponible).
        QByteArray bytes;
        const IConnector::Outcome fo = connector->fetch(params, creds, item.name, bytes, error);
        // Echec partiel : on garde les items DEJA recuperes (r.items) pour que le
        // commit les conserve ; l'issue d'erreur est simplement reportee dessus.
        if (fo != IConnector::Outcome::Ok) { r.outcome = fo; r.error = error; return r; }
        r.items.push_back({ item.name, bytes, item.period });
    }
    r.outcome = IConnector::Outcome::Ok;
    return r;
}
} // namespace

Collector::Collector(QString dataRoot, QString vaultRoot, QStringList fsAllowedRoots,
                     QObject* parent)
    : QObject(parent),
      m_registryPath(QDir(dataRoot).filePath(QStringLiteral("registry.json"))),
      m_store(dataRoot),
      m_vault(vaultRoot) {
    m_store.init();
    m_vault.init();
    // Reprise du registre AVANT l'ordonnanceur : un redemarrage ne doit jamais
    // rendre le collecteur amnesique (sinon plus aucune collecte tant que le
    // fournisseur, p. ex. SiteWatch, n'est pas relance et ne re-pousse pas).
    loadRegistry();

    // Plan de donnees : enregistrement des connecteurs. Chacun declare sa
    // capacite, surfacee dans /status (CONTRAT.md §2, §7.2).
    // Le coffre et le magasin sont interdits au connecteur `fs` meme sous une racine
    // autorisee : sinon une source pourrait collecter vault.key puis la servir.
    registerConnector(new FsConnector(std::move(fsAllowedRoots), { dataRoot, vaultRoot }));
    registerConnector(new GitHubTrafficConnector());
#ifdef MORFCOLLECTOR_HAVE_SFTP
    registerConnector(new SftpConnector());
#endif

    // Ordonnanceur : declenche les collectes planifiees dues, meme fournisseur
    // ferme (autonomie, CONTRAT.md §4.5).
    m_scheduler = new QTimer(this);
    m_scheduler->setInterval(kSchedulerTickMs);
    connect(m_scheduler, &QTimer::timeout, this, &Collector::onSchedulerTick);
    m_scheduler->start();
}

Collector::~Collector() {
    // Les travaux QtConcurrent en vol utilisent les connecteurs : les attendre AVANT
    // de les supprimer (sinon use-after-free). On coupe d'abord le commit (signal
    // finished) : l'objet est en cours de destruction. Les delais reseau des
    // connecteurs bornent l'attente.
    m_scheduler->stop();
    for (auto* w : findChildren<QFutureWatcherBase*>())
        w->disconnect();
    for (QFuture<void>& job : m_jobs)
        job.waitForFinished();
    for (IConnector* c : m_connectors)
        delete c;
}

// Le registre ne contient AUCUN secret (params de connexion non sensibles et
// credentials_ref, jamais les secrets : ils restent dans le coffre chiffre).
void Collector::saveRegistry() {
    QSaveFile f(m_registryPath);
    const QByteArray bytes = QJsonDocument(m_sources.toJson()).toJson(QJsonDocument::Indented);
    if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size() || !f.commit())
        qWarning().noquote() << "morfCollector : registre non persiste :" << m_registryPath;
}

void Collector::loadRegistry() {
    QFile f(m_registryPath);
    if (!f.open(QIODevice::ReadOnly))
        return;   // premier demarrage (ou mise a jour depuis < 0.12) : registre vide
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        qWarning().noquote() << "morfCollector : registre illisible, ignore :" << m_registryPath;
        return;
    }
    m_sources.fromJson(doc.object());
    qInfo().noquote() << "morfCollector : registre repris," << m_sources.count() << "source(s)";
}

void Collector::registerConnector(IConnector* c) {
    if (c)
        m_connectors.insert(c->name(), c);
}

// --- Manifeste ---------------------------------------------------------------

void Collector::applyManifest(const QJsonObject& root, int& httpCode, QJsonObject& body) {
    Manifest manifest;
    QString  error;
    if (!Manifest::parse(root, manifest, error)) {
        httpCode = 422;
        body = QJsonObject{ {"error", "manifeste non applicable"}, {"detail", error} };
        return;
    }

    const SourceRegistry::ApplyResult r = m_sources.apply(manifest);
    if (r.status == SourceRegistry::Apply::Applied)
        saveRegistry();
    switch (r.status) {
        case SourceRegistry::Apply::Applied:
            httpCode = 200;
            body = QJsonObject{
                {"status", "applied"},
                {"provider", manifest.provider.instance},
                {"generation", r.generation},
                {"revision", static_cast<double>(r.revision)},
                {"detail", r.message},
            };
            break;
        case SourceRegistry::Apply::IgnoredStale:
            httpCode = 409;
            body = QJsonObject{
                {"status", "ignored_stale"},
                {"applied_revision", static_cast<double>(r.revision)},
                {"detail", r.message},
            };
            break;
        case SourceRegistry::Apply::RejectedOwnership:
            httpCode = 409;
            body = QJsonObject{ {"status", "rejected_ownership"}, {"detail", r.message} };
            break;
    }
}

bool Collector::manifestState(const QString& providerInstance, QJsonObject& out) const {
    QString generation;
    qint64  revision = 0;
    if (!m_sources.stateOf(providerInstance, generation, revision))
        return false;
    out = QJsonObject{
        {"provider", providerInstance},
        {"generation", generation},
        {"revision", static_cast<double>(revision)},
    };
    return true;
}

// --- Lecture -----------------------------------------------------------------

QJsonObject Collector::enrich(const Source* s, bool detail) const {
    QJsonObject o = detail ? s->detailJson() : s->summaryJson();
    o["objects"] = static_cast<double>(m_store.objectCountOf(s->id()));
    o["bytes"]   = static_cast<double>(m_store.bytesOf(s->id()));
    return o;
}

QJsonObject Collector::sourcesEnvelope() const {
    QJsonArray arr;
    for (Source* s : const_cast<SourceRegistry&>(m_sources).all())
        arr.append(enrich(s, false));
    return QJsonObject{
        {"sources", arr},
        {"count", m_sources.count()},
        {"ts", static_cast<double>(QDateTime::currentSecsSinceEpoch())},
    };
}

bool Collector::sourceDetail(const QString& id, QJsonObject& out) const {
    const Source* s = m_sources.find(id);
    if (!s)
        return false;
    out = enrich(s, true);
    return true;
}

// L'existence d'une source, pour la LECTURE de ce qu'elle a conservé, est établie
// par l'INDEX (objets sur disque), pas par le manifeste courant : le manifeste dit
// ce qu'il faut COLLECTER, l'index dit ce qui est CONSERVÉ (CONTRAT.md §5). Un
// objet archivé reste donc consultable même si sa source n'est plus chargée
// (collecteur redémarré avant re-push, source retirée). Trois cas :
//   - source connue de l'index (a des objets)      -> 200 + objets ;
//   - source connue du manifeste mais sans objet   -> 200 + liste vide ;
//   - source totalement inconnue (ni l'un ni l'autre) -> 404.
// Ce n'est pas une frontière d'autorisation (confiance LAN, CONTRAT.md §7.3) ;
// deleteSourceObjects applique déjà cette autorité de l'index.
bool Collector::isKnownSource(const QString& id) const {
    return m_sources.find(id) != nullptr || m_store.objectCountOf(id) > 0;
}

bool Collector::periods(const QString& id, QJsonArray& out) const {
    if (!isKnownSource(id))
        return false;
    out = QJsonArray{};
    for (const QString& p : m_store.periodsOf(id))
        out.append(p);
    return true;
}

bool Collector::objects(const QString& id, QJsonArray& out) const {
    if (!isKnownSource(id))
        return false;
    out = QJsonArray{};
    for (const CollectedObject& o : m_store.objectsOf(id))
        out.append(o.toJson());
    return true;
}

bool Collector::readObject(const QString& objectId, QByteArray& out, QString& originalName) const {
    return m_store.readObject(objectId, out, originalName);
}

// --- Pipeline de collecte (asynchrone) ---------------------------------------

QJsonObject Collector::activityJson() const {
    // Une collecte dure quelques secondes : l'activite n'existe que tant qu'au moins
    // une source est en vol. `current` = sources en cours, `detail` = leur liste
    // (courte) ; `started_at` = la plus ancienne, pour une duree honnete.
    if (m_inFlight.isEmpty())
        return {};
    qint64 oldest = 0;
    QStringList ids;
    for (auto it = m_inFlight.constBegin(); it != m_inFlight.constEnd(); ++it) {
        if (oldest == 0 || it.value() < oldest)
            oldest = it.value();
        ids << it.key();
    }
    ids.sort();
    QJsonObject a;
    a["type"]       = QStringLiteral("collecte");
    a["state"]      = QStringLiteral("running");
    a["started_at"] = static_cast<double>(oldest);
    a["current"]    = static_cast<double>(m_inFlight.size());
    a["detail"]     = ids.mid(0, 3).join(QStringLiteral(", ")) +
                      (ids.size() > 3 ? QStringLiteral(" +%1").arg(ids.size() - 3) : QString());
    return a;
}

void Collector::startCollection(Source* s) {
    const QString id = s->id();
    if (m_inFlight.contains(id))
        return;   // une collecte de cette source est deja en cours

    IConnector* connector = m_connectors.value(s->connectorName(), nullptr);
    if (!connector) {
        s->setOperationalState(OperationalState::Error);
        s->setLastError(QStringLiteral("connecteur inconnu : %1").arg(s->connectorName()));
        return;
    }

    // Validation rapide sur le thread principal (pas d'E/S).
    const QJsonObject params = s->params();
    QString error;
    if (!connector->validate(params, error)) {
        s->setOperationalState(OperationalState::Error);
        s->setLastError(error);
        return;
    }

    // Instantane transmis au thread de travail (aucune reference partagee).
    const QJsonObject creds     = m_vault.get(s->credentialsRef());
    const QJsonObject retention = s->retention();
    // Reference de deduplication : la taille du dernier etat conserve, par nom.
    // objectsOf est trie par date croissante -> le plus recent gagne pour un nom
    // donne (cas d'anciens doublons herites d'avant l'upsert).
    QHash<QString, qint64> knownSizes;
    for (const CollectedObject& o : m_store.objectsOf(id))
        knownSizes.insert(o.originalName, o.size);

    s->setOperationalState(OperationalState::Collecting);
    m_inFlight.insert(id, QDateTime::currentSecsSinceEpoch());

    auto* watcher = new QFutureWatcher<CollectResult>(this);
    connect(watcher, &QFutureWatcherBase::finished, this,
            [this, watcher, id, retention]() {
        const CollectResult r = watcher->result();
        watcher->deleteLater();
        m_inFlight.remove(id);
        m_jobs.removeIf([](const QFuture<void>& j) { return j.isFinished(); });

        // La source a pu disparaitre (retrait + suppression) pendant le travail.
        Source* s2 = m_sources.find(id);
        if (!s2)
            return;

        // Commit sur le thread principal : ecriture dans l'ObjectStore. Fait AVANT de
        // regarder l'issue : un echec partiel (un fichier sur dix en erreur) ne doit
        // pas jeter les fichiers deja recuperes ; la taille connue mise a jour evite
        // aussi de les retelecharger a la prochaine collecte.
        for (const Fetched& f : r.items) {
            bool ok = false;
            m_store.put(id, f.name, f.bytes, f.period, ok);
            if (!ok) {
                s2->setOperationalState(OperationalState::Error);
                s2->setLastError(QStringLiteral("ecriture impossible : %1").arg(f.name));
                return;
            }
        }
        if (r.outcome != IConnector::Outcome::Ok) {
            s2->setOperationalState(opStateFor(r.outcome));
            s2->setLastError(r.error);
            return;
        }
        m_store.applyRetention(id, retention);
        s2->setLastCollectTs(QDateTime::currentSecsSinceEpoch());
        s2->clearLastError();
        s2->setOperationalState(OperationalState::Waiting);
        saveRegistry();   // la derniere collecte doit survivre a un redemarrage
    });

    const QFuture<CollectResult> job = QtConcurrent::run(runJob, connector, params, creds, knownSizes);
    m_jobs.append(QFuture<void>(job));
    watcher->setFuture(job);
}

void Collector::onSchedulerTick() {
    const QDateTime nowDt = QDateTime::currentDateTime();
    const qint64    now   = nowDt.toSecsSinceEpoch();
    for (Source* s : m_sources.all()) {
        if (s->adminState() != AdminState::Active)
            continue;

        // Priorite au rendez-vous quotidien "HH:MM" (heure locale) s'il est
        // declare. Collecte une fois par jour, a l'heure cible ou apres (rattrapage
        // si la machine etait eteinte a l'heure dite).
        const QString dailyAt = s->scheduleDailyAt();
        if (!dailyAt.isEmpty()) {
            const QTime t = QTime::fromString(dailyAt, QStringLiteral("HH:mm"));
            if (!t.isValid())
                continue;
            const QDateTime target(nowDt.date(), t);
            if (nowDt >= target && s->lastCollectTs() < target.toSecsSinceEpoch())
                startCollection(s);
            continue;
        }

        // Sinon, intervalle simple.
        const int minutes = s->scheduleMinutes();
        if (minutes > 0 && now - s->lastCollectTs() >= static_cast<qint64>(minutes) * 60)
            startCollection(s);
    }
}

// --- Administration ----------------------------------------------------------

bool Collector::suspend(const QString& id) {
    Source* s = m_sources.find(id);
    if (!s)
        return false;
    s->operatorSuspend();
    saveRegistry();
    return true;
}

bool Collector::resume(const QString& id) {
    Source* s = m_sources.find(id);
    if (!s)
        return false;
    s->operatorResume();
    saveRegistry();
    return true;
}

Collector::Op Collector::collectNow(const QString& id, QJsonObject& out) {
    Source* s = m_sources.find(id);
    if (!s)
        return Op::NotFound;
    if (s->adminState() != AdminState::Active) {
        out = QJsonObject{ {"error", "source non active"},
                           {"admin_state", QString::fromLatin1(toString(s->adminState()))} };
        return Op::Conflict;
    }
    const bool already = m_inFlight.contains(id);
    startCollection(s);   // asynchrone : le resultat vit dans l'etat de la source
    out = QJsonObject{
        {"status", already ? "already_running" : "accepted"},
        {"source_id", id},
        {"detail", "collecte lancee ; suivre l'etat via GET /sources/{id}"},
    };
    return Op::Done;   // -> 202 Accepted
}

bool Collector::consumeObject(const QString& objectId, const QString& by) {
    return m_store.markConsumed(objectId, by);
}

bool Collector::deleteObject(const QString& objectId) {
    return m_store.removeObject(objectId);
}

Collector::Op Collector::deleteSourceObjects(const QString& id, int& removed) {
    const bool known = (m_sources.find(id) != nullptr);
    const bool hasObjects = (m_store.objectCountOf(id) > 0);
    if (!known && !hasObjects)
        return Op::NotFound;
    removed = m_store.removeAll(id);
    return Op::Done;
}

Collector::Op Collector::deleteSource(const QString& id) {
    Source* s = m_sources.find(id);
    if (!s)
        return Op::NotFound;
    if (s->adminState() != AdminState::Retired)
        return Op::Conflict;   // seule une source RETIRED se supprime (CONTRAT.md §6.3)
    m_store.removeAll(id);
    m_sources.remove(id);
    saveRegistry();
    return Op::Done;
}

// --- Coffre ------------------------------------------------------------------

bool Collector::storeCredentials(const QString& ref, const QJsonObject& secret) {
    if (ref.isEmpty() || secret.isEmpty())
        return false;
    // Remise unique dans le coffre CHIFFRE au repos (CONTRAT.md §1.5). Jamais
    // journalise, jamais renvoye par aucune route.
    return m_vault.put(ref, secret);
}

// --- Capacites / metriques ---------------------------------------------------

QStringList Collector::capabilities() const {
    QStringList caps = m_connectors.keys();        // connecteurs reellement disponibles
    caps << QStringLiteral("delete") << QStringLiteral("retention");
    caps.sort();
    return caps;
}

QJsonObject Collector::metrics() const {
    QJsonObject m = m_sources.metrics();
    m["objects"]          = static_cast<double>(m_store.objectCount());
    m["bytes"]            = static_cast<double>(m_store.totalBytes());
    m["last_collect_ts"]  = static_cast<double>(m_store.lastCollectTs());
    m["credentials_refs"] = m_vault.size();
    return m;
}

QString Collector::state() const {
    return QStringLiteral("ok");
}

} // namespace morfcollector
