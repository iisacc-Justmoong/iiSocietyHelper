#include "../TestWorkspace.h"
#include <iiSocietyHelper/Sync/Synchronizer.h>
#include <iiSocietyHelper/Sync/Controller.h>
#include <SocietyDrive.h>
#include <SharedStorage.h>
#include <StorageMap.h>
#include <DirectoryMetadataIndex.h>
#include <iiFileProviderPresentation.h>
#include <QDir>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QFile>
#include <QJsonArray>
#include "../SignalRecorder.h"
#include "../QtEventWait.h"
#include <QCoreApplication>
#include <QEvent>
#include <exception>
#include <future>
#include <mutex>
#include <QTemporaryDir>
#include <QTimer>
#include <QElapsedTimer>
#include <QProcess>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>

using namespace iiSocietyHelper::Sync;
static void put(const QString &path, QByteArray data) { QDir().mkpath(QFileInfo(path).absolutePath()); QFile f(path); CTEST_CHECK(f.open(QIODevice::WriteOnly)); CTEST_COMPARE(f.write(data), data.size()); }
static QByteArray get(const QString &path) { QFile f(path); if (!f.open(QIODevice::ReadOnly)) return {}; return f.readAll(); }
class ClassificationTests : public QObject {
    void cycle(Replica &client, Replica &host, QList<QJsonObject> *requests = nullptr,
               const QString &clientPeer = QStringLiteral("client")) {
        Synchronizer sync(&client); helper_ctest::SignalRecorder completed(&sync, &Synchronizer::finished);
        bool scopeMatches = true;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
            if (requests) requests->append(wire.value("message").toObject());
            scopeMatches &= wire.value("scope").toString() == QString(64, 'a');
            const auto reply = host.handle(clientPeer, wire.value("message").toObject());
            sync.receive(id, {{"ok", true}, {"result", reply}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(completed.size(), 1, 20000);
        CTEST_CHECK(scopeMatches);
        CTEST_CHECK_MESSAGE(completed[0][1].toBool(), qPrintable(completed[0][2].toString()));
    }
public:
    // A generic host tombstone cannot independently retire a bound asset:
    // the authenticated metadata binding and any local draft need a single
    // recoverable transition. Until it exists, keep all local data usable.
    void hostTombstonePreservesBoundAssetAndPendingDraft() {
        QTemporaryDir hostRoot(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))+QStringLiteral("/classification-delete-host-XXXXXX.societycontainer"));
        QTemporaryDir clientRoot(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))+QStringLiteral("/classification-delete-client-XXXXXX.societycontainer"));
        CTEST_CHECK(hostRoot.isValid());CTEST_CHECK(clientRoot.isValid());
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        const QString native="Files/retained.txt",logical="files/retained.txt";const QByteArray payload("confirmed original");
        put(hostRoot.filePath(native),payload);
        iiFileProvider::DirectoryMetadataIndex owner(std::filesystem::path(hostRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::Create);
        const auto original=owner.observeAsset(native.toStdString());
        Replica host,client;CTEST_CHECK(host.open(hostRoot.path(),QString(64,'a')));CTEST_CHECK(client.open(clientRoot.path(),QString(64,'a')));cycle(client,host);
        iiFileProvider::DirectoryMetadataIndex receiver(std::filesystem::path(clientRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::ReadWrite);
        const auto confirmed=receiver.read(native.toStdString());CTEST_CHECK(confirmed.has_value());
        auto edited=QJsonDocument::fromJson(QByteArray::fromStdString(*confirmed)).object();auto metadata=edited.value("metadata").toObject();
        metadata.insert("title","unsynchronized edit");edited.insert("metadata",metadata);edited.insert("revision",edited.value("revision").toInt()+1);
        iiFileProvider::ReplicaEditRequest draft;draft.action=iiFileProvider::ReplicaEditRequest::Action::Stage;draft.asset=native.toStdString();
        draft.expected=*confirmed;draft.document=QJsonDocument(edited).toJson(QJsonDocument::Compact).toStdString();
        CTEST_CHECK(receiver.replicaEdit(draft).applicable);
        const auto after=client.namespaceState().value("sequence").toString().toLongLong();
        CTEST_CHECK(owner.erase(native.toStdString(),original));CTEST_CHECK(QFile::remove(hostRoot.filePath(native)));
        CTEST_CHECK_MESSAGE(host.scan(),qPrintable(host.errorString()));
        CTEST_CHECK_MESSAGE(client.acceptJournal("host",host.journal(after,0)),qPrintable(client.errorString()));
        auto tombstone=host.objectMetadata(logical);tombstone.remove("locations");CTEST_COMPARE(tombstone.value("kind").toString(),QString("deleted"));
        const auto response=client.handle("host",{{"action","begin"},{"entry",tombstone}});
        CTEST_CHECK(!response.value("ok").toBool());
        CTEST_COMPARE(response.value("error").toString(),QString("classification_delete_requires_authority"));
        CTEST_COMPARE(get(clientRoot.filePath(native)),payload);CTEST_CHECK(receiver.read(native.toStdString())==*confirmed);
        draft.action=iiFileProvider::ReplicaEditRequest::Action::Inspect;
        CTEST_CHECK(receiver.replicaEdit(draft).found);
    }
    // A host proposal is not a committed classification until the caller's
    // journal transaction finishes. The ordinary scanner and byte service
    // must not publish or return the exchanged candidate in the meantime.
    void pendingHostClassificationIsNotScannedOrServed() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-intent-XXXXXX.societycontainer")));
        CTEST_CHECK(root.isValid()); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        put(root.filePath("Files/pending.txt"), "host payload");
        put(root.filePath("Files/unrelated.txt"), "other payload");
        put(root.filePath("Files/unrelated.txt.IISACC.JSON"), "{\"rating\":5}");
        put(root.filePath("Files/.iisacc.json"), "{\"user\":true}");
        const auto nativeRoot=std::filesystem::path(root.path().toStdU16String());
        iiFileProvider::DirectoryMetadataIndex index(nativeRoot,iiFileProvider::DirectoryMetadataIndex::Access::Create);
        const auto previous=index.observeAsset("Files/pending.txt");const auto initialState=index.inspectAsset("Files/pending.txt");
        auto proposal=QJsonDocument::fromJson(QByteArray::fromStdString(previous)).object();
        auto metadata=proposal.value("metadata").toObject();metadata.insert("title","Pending");
        proposal.insert("metadata",metadata);proposal.insert("revision",2);
        const auto next=QJsonDocument(proposal).toJson(QJsonDocument::Compact).toStdString();
        Replica host;CTEST_CHECK(host.open(root.path(),QString(64,'a')));CTEST_CHECK(host.scan());
        const auto before=host.record("files/pending.txt.iisacc.json");CTEST_CHECK(!before.isEmpty());
        const auto other=host.record("files/unrelated.txt.IISACC.JSON");CTEST_CHECK(!other.isEmpty());
        CTEST_CHECK(!host.record("files/.iisacc.json").isEmpty());
        iiFileProvider::HostMetadataEditRequest edit;
        edit.action=iiFileProvider::HostMetadataEditRequest::Action::Prepare;
        edit.asset="Files/pending.txt";edit.operation=std::string(64,'1');edit.context=std::string(64,'a');
        edit.expected=previous;edit.document=next;
#ifdef Q_OS_WIN
        // The test is the host transaction owner here. Coordinate the
        // inspection through resolution with the NTFS preview publisher.
        iiFileProvider::native::SourceAccess source(nativeRoot/"Files/pending.txt");
        std::unique_lock publishing(source);
#endif
        const auto currentState=index.inspectAsset("Files/pending.txt");
        if (initialState.identity!=currentState.identity || initialState.contentVersion!=currentState.contentVersion ||
            initialState.size!=currentState.size) {
            auto stale=edit;stale.original=initialState;bool rejected=false;
            try { (void)index.hostMetadataEdit(stale); } catch (const std::exception &) { rejected=true; }
            CTEST_CHECK(rejected);
        }
        edit.original=currentState;
        CTEST_CHECK(index.hostMetadataEdit(edit).phase==iiFileProvider::HostMetadataEditResult::Phase::Prepared);
        CTEST_CHECK(!host.scan());
        CTEST_COMPARE(host.errorString(),QString("classification_edit_pending"));
        CTEST_CHECK(!host.handle("client",{{"action","describe"}}).value("ok").toBool());
        CTEST_CHECK(!host.journal(0,0).value("ok").toBool());
        CTEST_CHECK(!host.changes(0,0).value("ok").toBool());
        CTEST_CHECK(!host.handle("client",{{"action","drive.catalog"},{"container",host.containerId()}}).value("ok").toBool());
        const auto response=host.handle("client",{{"action","read"},{"entry",before},{"offset","0"}});
        CTEST_CHECK(!response.value("ok").toBool());
        const auto otherResponse=host.handle("client",{{"action","read"},{"entry",other},{"offset","0"}});
        CTEST_CHECK(!otherResponse.value("ok").toBool());
        CTEST_COMPARE(otherResponse.value("error").toString(),QString("classification_edit_pending"));
        CTEST_COMPARE(host.record("files/pending.txt.iisacc.json").value("revision"),before.value("revision"));
        edit.action=iiFileProvider::HostMetadataEditRequest::Action::Publish;
        CTEST_CHECK(index.hostMetadataEdit(edit).phase==iiFileProvider::HostMetadataEditResult::Phase::Published);
        CTEST_CHECK(!host.scan());
        CTEST_COMPARE(host.record("files/pending.txt.iisacc.json").value("revision"),before.value("revision"));
        edit.action=iiFileProvider::HostMetadataEditRequest::Action::Complete;edit.receipt=std::string(64,'c');
        CTEST_CHECK(index.hostMetadataEdit(edit).phase==iiFileProvider::HostMetadataEditResult::Phase::Completed);
#ifdef Q_OS_WIN
        publishing.unlock();
#endif
        CTEST_CHECK_MESSAGE(host.scan(),qPrintable(host.errorString()));
        CTEST_COMPARE(get(root.filePath("Files/pending.txt")),QByteArray("host payload"));
    }
    void earlierOwnClassificationReceiptDoesNotBlockNewFiles() {
        const auto root=society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY));
        QTemporaryDir hostRoot(root+QStringLiteral("/receipt-h-XXXXXX.societycontainer"));
        QTemporaryDir clientRoot(root+QStringLiteral("/receipt-c-XXXXXX.societycontainer"));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        Replica host,client;
        CTEST_CHECK(host.open(hostRoot.path(),QString(64,'a')));
        CTEST_CHECK(client.open(clientRoot.path(),QString(64,'a')));
        cycle(client,host);
        const QString local="Files/photo.txt.iisacc.json", key="files/photo.txt.iisacc.json";
        const QByteArray old=R"({"title":"published"})", draft=R"({"title":"new local edit"})";
        put(clientRoot.filePath(local),old);
        CTEST_CHECK(client.scan());
        const auto proposed=client.record(key);
        CTEST_CHECK(proposed.value("baseRevision").toString().isEmpty());
        const auto accepted=host.handle("upload",{{"action","commit"},{"entry",proposed},
            {"inlineData",QString::fromLatin1(old.toBase64())}});
        CTEST_CHECK_MESSAGE(accepted.value("ok").toBool(),qPrintable(accepted.value("error").toString()));
        const auto revision=host.record(key).value("revision");
        CTEST_CHECK(!revision.toString().isEmpty());
        // The host committed the first proposal. The client has not seen
        // its receipt and now owns a newer, uncoordinated local draft.
        put(clientRoot.filePath(local),draft);
        CTEST_CHECK(client.scan());
        const auto edited=client.record(key);
        CTEST_CHECK(edited.value("version")!=proposed.value("version"));
        const auto held=client.changes().value("entries").toArray();
        qint64 pending=0;
        for(const auto &v:held)if(v.toObject().value("path")==key)
            pending=v.toObject().value("sequence").toString().toLongLong();
        CTEST_CHECK(pending>0);
        put(clientRoot.filePath("Generation History/next.png"),"independent output");
        cycle(client,host);
        CTEST_COMPARE(get(hostRoot.filePath("Generation History/next.png")),QByteArray("independent output"));
        CTEST_COMPARE(get(clientRoot.filePath(local)),draft);
        CTEST_COMPARE(get(hostRoot.filePath(local)),old);
        CTEST_COMPARE(host.record(key).value("revision"),revision);
        CTEST_COMPARE(client.record(key).value("baseRevision"),revision);
        CTEST_COMPARE(client.record(key).value("version"),edited.value("version"));
        CTEST_CHECK(!client.record(key).contains("revision"));
        CTEST_CHECK(client.peerState("host").value("pushed").toString().toLongLong()<pending);
        CTEST_CHECK(!client.record("generation-history/next.png").value("revision").toString().isEmpty());
        CTEST_COMPARE(client.record("generation-history/next.png").value("revision"),
                      host.record("generation-history/next.png").value("revision"));
    }
    // An authenticated generic upload has only the document base and must
    // not replace the host's existing companion without the original's base.
    void genericUploadCannotOverwriteHostClassification() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-upload-host-XXXXXX.societycontainer")));
        QTemporaryDir clientRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-upload-client-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        put(hostRoot.filePath("Files/guarded.txt"),"host original");
        iiFileProvider::DirectoryMetadataIndex index(std::filesystem::path(hostRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::Create);
        const auto previous=index.observeAsset("Files/guarded.txt");
        Replica host,client;CTEST_CHECK(host.open(hostRoot.path(),QString(64,'a')));CTEST_CHECK(client.open(clientRoot.path(),QString(64,'a')));
        cycle(client,host);
        auto edited=QJsonDocument::fromJson(QByteArray::fromStdString(previous)).object();
        auto metadata=edited.value("metadata").toObject();metadata.insert("title","Uncoordinated");
        edited.insert("metadata",metadata);edited.insert("revision",2);
        const auto bytes=QJsonDocument(edited).toJson(QJsonDocument::Compact);
        put(clientRoot.filePath("Files/guarded.txt.iisacc.json"),bytes);
        CTEST_CHECK_MESSAGE(client.scan(),qPrintable(client.errorString()));
        const auto entry=client.record("files/guarded.txt.iisacc.json");CTEST_CHECK(!entry.isEmpty());
        const auto response=host.handle("unannounced-client",{{"action","commit"},{"entry",entry},{"inlineData",QString::fromLatin1(bytes.toBase64())}});
        CTEST_CHECK(!response.value("ok").toBool());
        CTEST_CHECK_MESSAGE(response.value("error").toString()=="classification_edit_requires_authority",
                            qPrintable(QString::fromUtf8(QJsonDocument(response).toJson(QJsonDocument::Compact))));
        CTEST_COMPARE(get(hostRoot.filePath("Files/guarded.txt.iisacc.json")),QByteArray::fromStdString(previous));
        CTEST_COMPARE(get(clientRoot.filePath("Files/guarded.txt.iisacc.json")),bytes);
        CTEST_COMPARE(get(hostRoot.filePath("Files/guarded.txt")),QByteArray("host original"));
    }
    // Even a committed host revision cannot replace an existing local
    // classification through the generic transfer path: that path lacks the
    // original revision and durable replica-rebind evidence.
    void genericDownloadCannotOverwriteBoundClassification() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-download-host-XXXXXX.societycontainer")));
        QTemporaryDir clientRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-download-client-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        put(hostRoot.filePath("Files/guarded.txt"),"host original");
        iiFileProvider::DirectoryMetadataIndex index(std::filesystem::path(hostRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::Create);
        const auto previous=index.observeAsset("Files/guarded.txt");
        Replica host,client;CTEST_CHECK(host.open(hostRoot.path(),QString(64,'a')));CTEST_CHECK(client.open(clientRoot.path(),QString(64,'a')));
        cycle(client,host);
        auto edited=QJsonDocument::fromJson(QByteArray::fromStdString(previous)).object();
        auto metadata=edited.value("metadata").toObject();metadata.insert("title","Host update");
        edited.insert("metadata",metadata);edited.insert("revision",2);
        const auto bytes=QJsonDocument(edited).toJson(QJsonDocument::Compact);
        index.put("Files/guarded.txt",bytes.toStdString(),previous);CTEST_CHECK_MESSAGE(host.scan(),qPrintable(host.errorString()));
        const auto after=client.namespaceState().value("sequence").toString().toLongLong();
        const auto journal=host.journal(after,0);CTEST_CHECK(journal.value("ok").toBool());
        CTEST_CHECK_MESSAGE(client.acceptJournal("host",journal),qPrintable(client.errorString()));
        auto entry=host.objectMetadata("files/guarded.txt.iisacc.json");entry.remove("locations");
        CTEST_CHECK(!client.acceptMetadata("host",entry));
        CTEST_COMPARE(client.errorString(),QString("classification_edit_requires_authority"));
        CTEST_COMPARE(get(clientRoot.filePath("Files/guarded.txt.iisacc.json")),QByteArray::fromStdString(previous));
        const auto response=client.handle("host",{{"action","commit"},{"entry",entry},{"inlineData",QString::fromLatin1(bytes.toBase64())}});
        CTEST_CHECK(!response.value("ok").toBool());
        CTEST_COMPARE(response.value("error").toString(),QString("classification_edit_requires_authority"));
        CTEST_COMPARE(get(clientRoot.filePath("Files/guarded.txt.iisacc.json")),QByteArray::fromStdString(previous));
        CTEST_COMPARE(get(clientRoot.filePath("Files/guarded.txt")),QByteArray("host original"));
        iiFileProvider::DirectoryMetadataIndex receiver(std::filesystem::path(clientRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
        CTEST_CHECK(receiver.read("Files/guarded.txt")==previous);
    }
    // Equal bytes in a retained local file do not prove that this replica
    // installed the authenticated host's committed file and document.
    void identicalRetainedFilesDoNotAcquireReplicaClassification() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-retained-host-XXXXXX.societycontainer")));
        QTemporaryDir clientRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-retained-client-XXXXXX.societycontainer")));
        CTEST_CHECK(hostRoot.isValid()); CTEST_CHECK(clientRoot.isValid());
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        const QByteArray payload("identical retained payload");
        put(hostRoot.filePath("Files/prefilled.txt"), payload);
        put(clientRoot.filePath("Files/prefilled.txt"), payload);
        std::string document;
        {
            iiFileProvider::DirectoryMetadataIndex hostIndex(std::filesystem::path(hostRoot.path().toStdU16String()), iiFileProvider::DirectoryMetadataIndex::Access::Create);
            document = hostIndex.observeAsset("Files/prefilled.txt");
        }
        put(clientRoot.filePath("Files/prefilled.txt.iisacc.json"), QByteArray::fromStdString(document));
        {
            iiFileProvider::DirectoryMetadataIndex clientIndex(std::filesystem::path(clientRoot.path().toStdU16String()), iiFileProvider::DirectoryMetadataIndex::Access::Create);
            CTEST_CHECK(!clientIndex.contains("Files/prefilled.txt"));
        }
        Replica host, client; CTEST_CHECK(host.open(hostRoot.path(), QString(64, 'a'))); CTEST_CHECK(client.open(clientRoot.path(), QString(64, 'a')));
        Synchronizer sync(&client); CTEST_CHECK(sync.setMergeInitialLocalFiles(true)); sync.setExpectedHost("host", host.containerId());
        helper_ctest::SignalRecorder completed(&sync, &Synchronizer::finished);
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
            sync.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(completed.size(), 1, 20000);
        CTEST_CHECK_MESSAGE(completed[0][1].toBool(), qPrintable(completed[0][2].toString()));
        iiFileProvider::DirectoryMetadataIndex clientIndex(std::filesystem::path(clientRoot.path().toStdU16String()), iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
        CTEST_CHECK(!clientIndex.contains("Files/prefilled.txt"));
        CTEST_COMPARE(get(clientRoot.filePath("Files/prefilled.txt")), payload);
        CTEST_COMPARE(get(clientRoot.filePath("Files/prefilled.txt.iisacc.json")), QByteArray::fromStdString(document));
    }
    // A valid authenticated envelope does not make an assertion consistent
    // with the already accepted host journal. Reject a modified pair proof.
    void alteredClassificationProofCannotBeAdopted() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-proof-host-XXXXXX.societycontainer")));
        QTemporaryDir clientRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-proof-client-XXXXXX.societycontainer")));
        CTEST_CHECK(hostRoot.isValid()); CTEST_CHECK(clientRoot.isValid());
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        const QByteArray payload("proof-bound original"); put(hostRoot.filePath("Files/guarded.txt"), payload);
        std::string document;
        {
            iiFileProvider::DirectoryMetadataIndex index(std::filesystem::path(hostRoot.path().toStdU16String()), iiFileProvider::DirectoryMetadataIndex::Access::Create);
            document = index.observeAsset("Files/guarded.txt");
        }
        Replica host, client; CTEST_CHECK(host.open(hostRoot.path(), QString(64, 'a'))); CTEST_CHECK(host.scan());
        CTEST_CHECK(client.open(clientRoot.path(), QString(64, 'a')));
        Synchronizer sync(&client); helper_ctest::SignalRecorder completed(&sync, &Synchronizer::finished); bool altered = false;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
            const auto message = wire.value("message").toObject(); auto reply = host.handle("client", message);
            if (message.value("action") == "drive.classificationBinding" && reply.value("ok").toBool()) {
                altered = true; reply.insert("assetHash", QString(64, '0'));
            }
            sync.receive(id, {{"ok", true}, {"result", reply}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(completed.size(), 1, 20000);
        CTEST_CHECK(altered); CTEST_CHECK(!completed[0][1].toBool());
        CTEST_COMPARE(completed[0][2].toString(), QString("invalid_classification_binding"));
        CTEST_COMPARE(get(hostRoot.filePath("Files/guarded.txt")), payload);
        CTEST_COMPARE(get(hostRoot.filePath("Files/guarded.txt.iisacc.json")), QByteArray::fromStdString(document));
    }
    // A stopped verification must leave an already received original intact
    // and must not publish a usable local classification binding.
    void cancelledClassificationVerificationDoesNotBind() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-cancel-host-XXXXXX.societycontainer")));
        QTemporaryDir clientRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-cancel-client-XXXXXX.societycontainer")));
        CTEST_CHECK(hostRoot.isValid()); CTEST_CHECK(clientRoot.isValid());
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        const QByteArray payload("cancellable verified original"); put(hostRoot.filePath("Files/cancelled.txt"), payload);
        {
            iiFileProvider::DirectoryMetadataIndex index(std::filesystem::path(hostRoot.path().toStdU16String()), iiFileProvider::DirectoryMetadataIndex::Access::Create);
            (void)index.observeAsset("Files/cancelled.txt");
        }
        Replica host, client; CTEST_CHECK(host.open(hostRoot.path(), QString(64, 'a'))); CTEST_CHECK(client.open(clientRoot.path(), QString(64, 'a')));
        std::stop_source cancelled; cancelled.request_stop(); client.setVerificationStopToken(cancelled.get_token());
        Synchronizer sync(&client); helper_ctest::SignalRecorder completed(&sync, &Synchronizer::finished);
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
            sync.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(completed.size(), 1, 20000);
        CTEST_CHECK(!completed[0][1].toBool()); CTEST_COMPARE(completed[0][2].toString(), QString("cancelled"));
        CTEST_COMPARE(get(clientRoot.filePath("Files/cancelled.txt")), payload);
        CTEST_CHECK(!QFileInfo::exists(clientRoot.filePath(".iisacc-file-provider/metadata-paths.sqlite3")));
    }
#ifdef Q_OS_WIN
    // Another process can attach an NTFS preview while the host proof is
    // in flight. Content, authority and the original file identity must
    // still agree before the receiver can bind its metadata.
    enum class Change { Preview, BeforeProof, IdenticalCopy, Edited };
    void previewDuringBinding(Change change) {
        const auto base=society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY));
        QTemporaryDir a(base+"/preview-inflight-a-XXXXXX.societycontainer");
        QTemporaryDir b(base+"/preview-inflight-b-XXXXXX.societycontainer");
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        const QString path="Files/asset.txt";
        const QByteArray payload="verified original";
        put(b.filePath(path),payload);
        iiFileProvider::DirectoryMetadataIndex owner(std::filesystem::path(b.path().toStdU16String()),
            iiFileProvider::DirectoryMetadataIndex::Access::Create);
        (void)owner.observeAsset(path.toStdString());
        Replica client,host;
        CTEST_CHECK(client.open(a.path(),QString(64,'a')));CTEST_CHECK(host.open(b.path(),QString(64,'a')));
        Synchronizer sync(&client);
        helper_ctest::SignalRecorder done(&sync,&Synchronizer::finished);
        bool injected=false,denied=false;
        auto changed=payload;changed[0]='X';
        connect(&sync,&Synchronizer::requestReady,&sync,[&](auto id,auto,auto wire) {
            const auto msg=wire.value("message").toObject();
            const auto result=host.handle("client",msg);
            const bool before=msg.value("action")=="read" &&
                msg.value("entry").toObject().value("path")=="files/asset.txt.iisacc.json";
            const bool atProof=msg.value("action")=="drive.classificationBinding";
            if(!injected && (change==Change::BeforeProof ? before : atProof) && result.value("ok").toBool()) {
                QProcess preview;
                preview.start(QCoreApplication::applicationFilePath(),{"--prepare-preview",a.filePath(path)});
                if(!preview.waitForFinished(20000) || preview.exitStatus()!=QProcess::NormalExit || preview.exitCode()) {
                    sync.stop();return;
                }
                if(change==Change::IdenticalCopy) {
                    if(!QFile::rename(a.filePath(path),a.filePath("Files/preserved.txt"))) { sync.stop();return; }
                    put(a.filePath(path),payload);
                }
                injected=true;
                if(change==Change::Edited) {
                    // Preserve the identity and size but change one byte.
                    QFile file(a.filePath(path));
                    if(!file.open(QIODevice::ReadWrite) || file.write("X",1)!=1 || !file.flush()) { sync.stop();return; }
                    file.close();
                    denied=!client.bindVerifiedClassification("host",result) &&
                        client.errorString()=="classification_binding_unavailable";
                    sync.stop();return;
                }
            }
            sync.receive(id,{{"ok",true},{"result",result}});
        });
        CTEST_CHECK(sync.start("host"));CTEST_WAIT_COMPARE_TIMEOUT(done.size(),1,20000);
        CTEST_CHECK(injected);
        if(change==Change::Edited) {
            CTEST_CHECK(denied);CTEST_CHECK(!client.resident("files/asset.txt"));
            CTEST_COMPARE(get(a.filePath(path)),changed);
            CTEST_COMPARE(get(b.filePath(path)),payload);
            return;
        }
        CTEST_CHECK_MESSAGE(done[0][1].toBool(),qPrintable(done[0][2].toString()));
        CTEST_COMPARE(get(a.filePath(path)),payload);
        if(change==Change::IdenticalCopy) {
            CTEST_COMPARE(get(a.filePath("Files/preserved.txt")),payload);
            CTEST_CHECK(!QFileInfo::exists(a.filePath(".iisacc-file-provider/metadata-paths.sqlite3")));
        } else {
            iiFileProvider::DirectoryMetadataIndex receiver(std::filesystem::path(a.path().toStdU16String()),
                iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
            CTEST_CHECK(receiver.read(path.toStdString()).has_value());
        }
    }
#endif
    // A transfer recorded before a different process generates its preview
    // must remain provably the same installation after this replica reopens.
    // Replacing it with an identical but distinct native file is not proof.
    void delayedClassificationSurvivesExternalPreview(bool replace) {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-preview-host-XXXXXX.societycontainer")));
        QTemporaryDir clientRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-preview-client-XXXXXX.societycontainer")));
        CTEST_CHECK(hostRoot.isValid()); CTEST_CHECK(clientRoot.isValid());
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        const QString asset = QStringLiteral("Files/delayed.txt");
        const QByteArray payload("host installed preview-safe content");
        put(hostRoot.filePath(asset), payload);
        {
            iiFileProvider::DirectoryMetadataIndex source(std::filesystem::path(hostRoot.path().toStdU16String()), iiFileProvider::DirectoryMetadataIndex::Access::Create);
            (void)source.observeAsset("Files/delayed.txt");
        }
        Replica host, client; CTEST_CHECK(host.open(hostRoot.path(), QString(64, 'a')));
        CTEST_CHECK(client.open(clientRoot.path(), QString(64, 'a')));
        std::stop_source stopped; stopped.request_stop(); client.setVerificationStopToken(stopped.get_token());
        {
            Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
            connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
                sync.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
            });
            CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
            CTEST_CHECK(!done[0][1].toBool()); CTEST_COMPARE(done[0][2].toString(), QString("cancelled"));
        }
        CTEST_COMPARE(get(clientRoot.filePath(asset)), payload);
        CTEST_CHECK(QFileInfo::exists(clientRoot.filePath(asset + ".iisacc.json")));
        client.close();
        QProcess preview;
        preview.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--prepare-preview"), clientRoot.filePath(asset)});
        CTEST_CHECK(preview.waitForFinished(20000));
        CTEST_COMPARE(preview.exitStatus(), QProcess::NormalExit); CTEST_COMPARE(preview.exitCode(), 0);
        if (replace) {
            CTEST_CHECK(QFile::rename(clientRoot.filePath(asset), clientRoot.filePath("Files/original-held.txt")));
            put(clientRoot.filePath(asset), payload);
        }
        CTEST_CHECK(client.open(clientRoot.path(), QString(64, 'a'))); client.setVerificationStopToken({});
        cycle(client, host);
        if (replace) {
            CTEST_CHECK(!QFileInfo::exists(clientRoot.filePath(".iisacc-file-provider/metadata-paths.sqlite3")));
            CTEST_COMPARE(get(clientRoot.filePath("Files/original-held.txt")), payload);
        } else {
            iiFileProvider::DirectoryMetadataIndex receiver(std::filesystem::path(clientRoot.path().toStdU16String()), iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
            CTEST_CHECK(receiver.read("Files/delayed.txt").has_value());
        }
        CTEST_COMPARE(get(clientRoot.filePath(asset)), payload);
    }
    // A host may assert a classification relationship only when both live
    // files still match their committed revisions and the provider verifies
    // that the document belongs to that asset. Replaced and unowned files
    // must not acquire an assertion merely because their paths match.
    void hostClassificationBindingRequiresVerifiedCommittedOwners() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-proof-XXXXXX.societycontainer")));
        CTEST_CHECK(root.isValid()); const auto drive = iiSocietyContainer::SocietyDrive::create(root.path()); CTEST_CHECK(drive);
        const QByteArray payload("host-owned classified asset"); put(root.filePath("Files/proof.txt"), payload);
        const auto nativeRoot = std::filesystem::path(root.path().toStdU16String());
        iiFileProvider::DirectoryMetadataIndex index(nativeRoot, iiFileProvider::DirectoryMetadataIndex::Access::Create);
        const auto initial = index.observeAsset("Files/proof.txt");
        auto document = QJsonDocument::fromJson(QByteArray::fromStdString(initial)).object();
        auto metadata = document.value("metadata").toObject(); metadata.insert("title", "Host proof title");
        document.insert("metadata", metadata); document.insert("revision", 2);
        index.put("Files/proof.txt", QJsonDocument(document).toJson(QJsonDocument::Compact).toStdString(), initial);
        Replica host; CTEST_CHECK(host.open(root.path(), QString(64, 'a'))); CTEST_CHECK(host.scan());
        const auto requestFor = [&](const QString &path) {
            const auto asset = host.objectMetadata(path), sidecar = host.objectMetadata(path + ".iisacc.json");
            CTEST_CHECK(!asset.value("revision").toString().isEmpty()); CTEST_CHECK(!sidecar.value("revision").toString().isEmpty());
            return QJsonObject{{"action", "drive.classificationBinding"}, {"container", drive->identifier()}, {"path", path},
                {"assetRevision", asset.value("revision")}, {"documentRevision", sidecar.value("revision")}};
        };
        const auto call = [&](const QJsonObject &request) { return host.handle("phone", request, false); };
        const auto request = requestFor("files/proof.txt");
        const auto result = call(request); CTEST_CHECK_MESSAGE(result.value("ok").toBool(), qPrintable(result.value("error").toString()));
        CTEST_COMPARE(result.value("schema").toInt(), 1); CTEST_COMPARE(result.value("path").toString(), QString("files/proof.txt"));
        CTEST_COMPARE(result.value("assetRevision"), request.value("assetRevision")); CTEST_COMPARE(result.value("documentRevision"), request.value("documentRevision"));
        CTEST_COMPARE(result.value("namespace"), host.namespaceState().value("namespace")); CTEST_COMPARE(result.value("authority"), host.namespaceState().value("authority"));
        CTEST_COMPARE(result.value("assetHash").toString(), QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex()));
        CTEST_COMPARE(result.value("documentHash").toString(), QString::fromLatin1(QCryptographicHash::hash(get(root.filePath("Files/proof.txt.iisacc.json")), QCryptographicHash::Sha256).toHex()));
        auto stale = request; stale.insert("assetRevision", QString(64, '0')); CTEST_CHECK(!call(stale).value("ok").toBool());
        stale = request; stale.insert("documentRevision", QString(64, '0')); CTEST_CHECK(!call(stale).value("ok").toBool());
        // A syntactically valid copied document is still unowned for another
        // original, even when both files are present in the host journal.
        put(root.filePath("Files/unowned.txt"), "different original");
        auto copied = document; copied.insert("path", "Files/unowned.txt");
        put(root.filePath("Files/unowned.txt.iisacc.json"), QJsonDocument(copied).toJson(QJsonDocument::Compact));
        CTEST_CHECK(host.scan()); const auto unowned = call(requestFor("files/unowned.txt"));
        CTEST_CHECK(!unowned.value("ok").toBool()); CTEST_CHECK(!unowned.contains("documentHash"));
        const auto beforeEdit = index.read("Files/proof.txt"); CTEST_CHECK(beforeEdit.has_value());
        document = QJsonDocument::fromJson(QByteArray::fromStdString(*beforeEdit)).object(); metadata = document.value("metadata").toObject();
        metadata.insert("title", "Host updated title"); document.insert("metadata", metadata); document.insert("revision", 3);
        index.put("Files/proof.txt", QJsonDocument(document).toJson(QJsonDocument::Compact).toStdString(), *beforeEdit);
        CTEST_CHECK(!call(request).value("ok").toBool()); CTEST_CHECK(host.scan());
        const auto updatedRequest = requestFor("files/proof.txt");
        const auto updated = call(updatedRequest); CTEST_CHECK_MESSAGE(updated.value("ok").toBool(), qPrintable(updated.value("error").toString()));
        CTEST_CHECK(updated.value("documentRevision") != request.value("documentRevision"));
        // Replica assumes an authenticated caller. Check the outer Controller
        // boundary as well so neither another peer nor another account scope
        // can obtain the binding assertion through the real request envelope.
        {
            Controller endpoint({}); endpoint.openHostAccess(root.path(), QString(64, 'a'));
            CTEST_WAIT_VERIFY(endpoint.available(), 20000); endpoint.setPeers({"trusted"}, {});
            const QJsonObject envelope{{"op", "society.sync"}, {"protocol", 2}, {"namespaceVersion", 1},
                {"scope", QString(64, 'a')}, {"token", QUuid::createUuid().toString(QUuid::WithoutBraces)}, {"message", updatedRequest}};
            CTEST_COMPARE(endpoint.handle("other", envelope).value("error").toString(), QString("sync_peer_not_authorized"));
            auto otherScope = envelope; otherScope.insert("scope", QString(64, 'b'));
            CTEST_COMPARE(endpoint.handle("trusted", otherScope).value("error").toString(), QString("sync_peer_not_authorized"));
            CTEST_CHECK(endpoint.handle("trusted", envelope).value("pending").toBool());
            QJsonObject routed;
            CTEST_WAIT_VERIFY(([&] { const auto reply = endpoint.handle("trusted", envelope);
                if (!reply.value("result").isObject()) return false; routed = reply.value("result").toObject(); return true; })(), 20000);
            CTEST_CHECK_MESSAGE(routed.value("ok").toBool(), qPrintable(routed.value("error").toString()));
            CTEST_COMPARE(routed.value("assetRevision"), updated.value("assetRevision"));
            CTEST_COMPARE(routed.value("documentRevision"), updated.value("documentRevision"));
            endpoint.closeAndWait();
        }
        CTEST_CHECK(QFile::rename(root.filePath("Files/proof.txt"), root.filePath("retained-original.txt")));
        put(root.filePath("Files/proof.txt"), "replacement");
        CTEST_CHECK(!call(requestFor("files/proof.txt")).value("ok").toBool());
        CTEST_COMPARE(get(root.filePath("retained-original.txt")), payload);
    }
    // Society normally exposes metadata before hydrating the requested file.
    // Once selected, the file's verified classification must be usable too.
    void classifiedOnDemandFileRetainsItsVerifiedMetadata() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-demand-host-XXXXXX.societycontainer")));
        QTemporaryDir phoneRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-demand-phone-XXXXXX.societycontainer")));
        CTEST_CHECK(hostRoot.isValid()); CTEST_CHECK(phoneRoot.isValid());
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(phoneRoot.path()));
        const QByteArray payload("on-demand classified bytes"); put(hostRoot.filePath("Files/selected.txt"), payload);
        {
            iiFileProvider::DirectoryMetadataIndex index(std::filesystem::path(hostRoot.path().toStdU16String()), iiFileProvider::DirectoryMetadataIndex::Access::Create);
            const auto initial = index.observeAsset("Files/selected.txt");
            auto document = QJsonDocument::fromJson(QByteArray::fromStdString(initial)).object();
            auto metadata = document.value("metadata").toObject(); metadata.insert("title", "Selected title");
            document.insert("metadata", metadata); document.insert("revision", 2);
            index.put("Files/selected.txt", QJsonDocument(document).toJson(QJsonDocument::Compact).toStdString(), initial);
        }
        Replica host, phone; CTEST_CHECK(host.open(hostRoot.path(), QString(64, 'a'))); CTEST_CHECK(phone.open(phoneRoot.path(), QString(64, 'a')));
        const auto demandCycle = [&] {
            Synchronizer sync(&phone); CTEST_CHECK(sync.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
            helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
            connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
                const auto response = host.handle("phone", wire.value("message").toObject());
                sync.receive(id, {{"ok", true}, {"result", response}});
            });
            CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
            CTEST_CHECK_MESSAGE(done[0][1].toBool(), qPrintable(done[0][2].toString()));
        };
        demandCycle();
        const auto drive = iiSocietyContainer::SocietyDrive::open(phoneRoot.path()); CTEST_CHECK(drive);
        iiSocietyContainer::StorageMap map(*drive);
        CTEST_CHECK(!phone.resident("files/selected.txt"));
        const auto request = map.request({"files/selected.txt"}); CTEST_CHECK(!request.isEmpty());
        demandCycle(); CTEST_CHECK(map.available({"files/selected.txt"}));
        CTEST_COMPARE(get(phoneRoot.filePath("Files/selected.txt")), payload);
        QString error; const auto storage = iiSocietyContainer::SharedStorage::open(phoneRoot.path(), &error);
        CTEST_CHECK_MESSAGE(storage.has_value(), qPrintable(error));
        const auto information = storage->fileInformation(iiSocietyContainer::StoreSection::Files, "selected.txt", &error);
        CTEST_CHECK_MESSAGE(!information.isEmpty(), qPrintable(error));
        const auto classification = information.value("classification").toObject();
        CTEST_COMPARE(classification.value("status").toString(), QString("ready"));
        CTEST_COMPARE(classification.value("metadata").toObject().value("title").toString(), QString("Selected title"));
    }
    // A host-only edit must advance an already bound receiver without
    // changing its resident original or losing the preceding classification.
    void hostClassificationEditRebindsAnUneditedReceiver() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-host-update-XXXXXX.societycontainer")));
        QTemporaryDir clientRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-receiver-update-XXXXXX.societycontainer")));
        CTEST_CHECK(hostRoot.isValid()); CTEST_CHECK(clientRoot.isValid());
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        const QString asset=QStringLiteral("Files/unchanged.txt");
        const QByteArray payload("original data remains on both devices");
        put(hostRoot.filePath(asset),payload);
        iiFileProvider::DirectoryMetadataIndex owner(std::filesystem::path(hostRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::Create);
        const auto previous=owner.observeAsset("Files/unchanged.txt");
        Replica host,client;CTEST_CHECK(host.open(hostRoot.path(),QString(64,'a')));CTEST_CHECK(client.open(clientRoot.path(),QString(64,'a')));
        cycle(client,host);
        const auto classification=[&] {
            QString error;const auto storage=iiSocietyContainer::SharedStorage::open(clientRoot.path(),&error);
            CTEST_CHECK_MESSAGE(storage.has_value(),qPrintable(error));
            const auto result=storage->fileInformation(iiSocietyContainer::StoreSection::Files,"unchanged.txt",&error);
            CTEST_CHECK_MESSAGE(!result.isEmpty(),qPrintable(error));return result.value("classification").toObject();
        };
        CTEST_COMPARE(classification().value("status").toString(),QString("ready"));
        auto next=QJsonDocument::fromJson(QByteArray::fromStdString(previous)).object();
        auto metadata=next.value("metadata").toObject();metadata.insert("title","Updated on host");
        next.insert("metadata",metadata);next.insert("revision",next.value("revision").toInt()+1);
        const auto nextBytes=QJsonDocument(next).toJson(QJsonDocument::Compact);
        owner.put("Files/unchanged.txt",nextBytes.toStdString(),previous);
        cycle(client,host);
        CTEST_COMPARE(get(hostRoot.filePath(asset)),payload);
        CTEST_COMPARE(get(clientRoot.filePath(asset)),payload);
        CTEST_COMPARE(get(clientRoot.filePath(asset+".iisacc.json")),nextBytes);
        const auto received=classification();
        CTEST_COMPARE(received.value("status").toString(),QString("ready"));
        CTEST_COMPARE(received.value("metadata").toObject().value("title").toString(),QString("Updated on host"));
    }
    // A modified assertion for a later host revision must not replace a
    // previously verified local companion or invalidate its prior binding.
    void alteredHostUpdateProofPreservesPriorClassification() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-update-proof-host-XXXXXX.societycontainer")));
        QTemporaryDir clientRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-update-proof-client-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        const QString native="Files/proof.txt";const QByteArray payload("original content");put(hostRoot.filePath(native),payload);
        iiFileProvider::DirectoryMetadataIndex owner(std::filesystem::path(hostRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::Create);
        const auto old=owner.observeAsset(native.toStdString());
        Replica host,client;CTEST_CHECK(host.open(hostRoot.path(),QString(64,'a')));CTEST_CHECK(client.open(clientRoot.path(),QString(64,'a')));
        cycle(client,host);
        auto next=QJsonDocument::fromJson(QByteArray::fromStdString(old)).object();
        auto metadata=next.value("metadata").toObject();metadata.insert("title","Unaccepted update");
        next.insert("metadata",metadata);next.insert("revision",2);
        owner.put(native.toStdString(),QJsonDocument(next).toJson(QJsonDocument::Compact).toStdString(),old);
        Synchronizer sync(&client);helper_ctest::SignalRecorder completed(&sync,&Synchronizer::finished);bool altered=false;
        connect(&sync,&Synchronizer::requestReady,&sync,[&](const QString &id,const QString &,const QJsonObject &wire) {
            const auto request=wire.value("message").toObject();auto reply=host.handle("client",request);
            if(request.value("action")=="drive.classificationBinding" && reply.value("ok").toBool()) {
                reply.insert("assetHash",QString(64,'0'));altered=true;
            }
            sync.receive(id,{{"ok",true},{"result",reply}});
        });
        CTEST_CHECK(sync.start("host"));CTEST_WAIT_COMPARE_TIMEOUT(completed.size(),1,20000);
        CTEST_CHECK(altered);CTEST_CHECK(!completed[0][1].toBool());
        CTEST_COMPARE(completed[0][2].toString(),QString("invalid_classification_binding"));
        CTEST_COMPARE(get(clientRoot.filePath(native)),payload);
        CTEST_COMPARE(get(clientRoot.filePath(native+".iisacc.json")),QByteArray::fromStdString(old));
        iiFileProvider::DirectoryMetadataIndex receiver(std::filesystem::path(clientRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
        CTEST_CHECK(receiver.read(native.toStdString())==old);
    }
    // An interrupted local publication is resumed from the journal-bound
    // intent before scanning can expose or reinterpret the candidate.
    void interruptedClassificationRebindResumesBeforeScanning([[maybe_unused]] bool changePayload=false) {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-resume-host-XXXXXX.societycontainer")));
        QTemporaryDir clientRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-resume-client-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        const QString path="files/recover.txt",native="Files/recover.txt";const QByteArray payload("preserved original");
        put(hostRoot.filePath(native),payload);
        iiFileProvider::DirectoryMetadataIndex owner(std::filesystem::path(hostRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::Create);
        const auto old=owner.observeAsset(native.toStdString());
        Replica host,client;CTEST_CHECK(host.open(hostRoot.path(),QString(64,'a')));CTEST_CHECK(client.open(clientRoot.path(),QString(64,'a')));
        cycle(client,host);
        auto next=QJsonDocument::fromJson(QByteArray::fromStdString(old)).object();
        auto metadata=next.value("metadata").toObject();metadata.insert("title","Recovered host title");
        next.insert("metadata",metadata);next.insert("revision",2);
        const auto bytes=QJsonDocument(next).toJson(QJsonDocument::Compact);
        owner.put(native.toStdString(),bytes.toStdString(),old);CTEST_CHECK_MESSAGE(host.scan(),qPrintable(host.errorString()));
        const auto journal=host.journal(client.namespaceState().value("sequence").toString().toLongLong(),0);
        CTEST_CHECK_MESSAGE(client.acceptJournal("host",journal),qPrintable(client.errorString()));
        auto asset=host.objectMetadata(path),document=host.objectMetadata(path+".iisacc.json");
        auto entry=document;entry.remove("locations");
        const auto proof=host.handle("client",{{"action","drive.classificationBinding"},{"container",host.containerId()},
            {"path",path},{"assetRevision",asset.value("revision")},{"documentRevision",document.value("revision")}});
        CTEST_CHECK_MESSAGE(proof.value("ok").toBool(),qPrintable(QString::fromUtf8(QJsonDocument(proof).toJson(QJsonDocument::Compact))));
        const QJsonObject operationFields{{"scope",QString(64,'a')},{"peer","host"},{"container",host.containerId()},
            {"authority",host.replicaId()},{"assetRevision",asset.value("revision")},{"documentRevision",document.value("revision")}};
        const auto operation=QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(operationFields).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex());
        client.close();
        const auto connection=QStringLiteral("classification-interruption-fixture");
        {
            auto database=QSqlDatabase::addDatabase("QSQLITE",connection);
            database.setDatabaseName(clientRoot.filePath(".society-sync/journal.sqlite"));CTEST_CHECK(database.open());
            QSqlQuery query(database);
            CTEST_CHECK(query.exec("CREATE TABLE IF NOT EXISTS sync_classification_rebinds(path TEXT PRIMARY KEY,peer TEXT NOT NULL,entry BLOB NOT NULL,proof BLOB NOT NULL,document BLOB NOT NULL,operation TEXT NOT NULL)"));
            query.prepare("INSERT INTO sync_classification_rebinds(path,peer,entry,proof,document,operation) VALUES(?,?,?,?,?,?)");
            query.addBindValue(path);query.addBindValue("host");query.addBindValue(QJsonDocument(entry).toJson(QJsonDocument::Compact));
            query.addBindValue(QJsonDocument(proof).toJson(QJsonDocument::Compact));query.addBindValue(bytes);query.addBindValue(operation);
            CTEST_CHECK_MESSAGE(query.exec(),qPrintable(query.lastError().text()));database.close();
        }
        QSqlDatabase::removeDatabase(connection);
        const iiFileProvider::ReplicaMetadataProof accepted{std::string(64,'a'),"host",host.containerId().toStdString(),
            host.replicaId().toStdString(),asset.value("revision").toString().toStdString(),document.value("revision").toString().toStdString(),
            asset.value("hash").toString().toStdString(),document.value("hash").toString().toStdString(),
            std::uint64_t(asset.value("size").toString().toULongLong()),std::uint64_t(document.value("size").toString().toULongLong())};
        {
            iiFileProvider::DirectoryMetadataIndex index(std::filesystem::path(clientRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::ReadWrite);
            iiFileProvider::ReplicaRebindRequest request;request.asset=native.toStdString();request.operation=operation.toStdString();
            request.document=bytes.toStdString();request.accepted=accepted;request.action=iiFileProvider::ReplicaRebindRequest::Action::Prepare;
            CTEST_CHECK(index.replicaRebind(request).phase==iiFileProvider::ReplicaRebindResult::Phase::Prepared);
            request.action=iiFileProvider::ReplicaRebindRequest::Action::Publish;
            CTEST_CHECK(index.replicaRebind(request).phase==iiFileProvider::ReplicaRebindResult::Phase::Published);
        }
#ifdef Q_OS_WIN
        // A preview can publish its NTFS stream during the handoff from
        // binding verification to the next Society operation. Exercise the
        // boundary synchronously on the first filesystem poll after Bind.
        iiFileProvider::DirectoryMetadataIndex observer(std::filesystem::path(clientRoot.path().toStdU16String()),
                                                       iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
        iiFileProvider::ReplicaRebindRequest inspect;
        inspect.asset=native.toStdString();inspect.operation=operation.toStdString();
        inspect.action=iiFileProvider::ReplicaRebindRequest::Action::Inspect;
        bool injected=false;
        QString injectionError;
        const QByteArray different(payload.size(),'X');
        client.setCancellation([&] {
            try {
                if(injected || observer.replicaRebind(inspect).phase!=iiFileProvider::ReplicaRebindResult::Phase::Bound)
                    return false;
                if(changePayload) {
                    QFile file(clientRoot.filePath(native));
                    injected=file.open(QIODevice::ReadWrite) && file.write(different)==different.size() && file.flush();
                    return false;
                }
                const iiFileProvider::native::FilePreview pixel{"image/png","image",
                    QByteArray::fromBase64("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGNYdeYuAAR3AlRxJ1j5AAAAAElFTkSuQmCC").toStdString(),1,1};
                injected=iiFileProvider::native::Presentation::attach(
                    std::filesystem::path(clientRoot.filePath(native).toStdU16String()),pixel,{{"phase","bound"}}).embedded;
            } catch(const std::exception &reason) {
                injectionError=QString::fromUtf8(reason.what());
                return true;
            }
            return false;
        });
#endif
        const bool reopened=client.open(clientRoot.path(),QString(64,'a'));
#ifdef Q_OS_WIN
        client.setCancellation({});
        CTEST_CHECK_MESSAGE(injectionError.isEmpty(),qPrintable(injectionError));
        CTEST_CHECK_MESSAGE(injected,qPrintable("rebind interrupted before the simulated write: " + client.errorString()));
        if(changePayload) {
            CTEST_CHECK(!reopened);
            CTEST_COMPARE(client.errorString(),QString("classification_rebind_conflict"));
            CTEST_CHECK(observer.replicaRebind(inspect).phase==iiFileProvider::ReplicaRebindResult::Phase::Bound);
            CTEST_COMPARE(get(clientRoot.filePath(native)),different);
            return;
        }
#endif
        CTEST_CHECK_MESSAGE(reopened,qPrintable(client.errorString()));
        CTEST_CHECK_MESSAGE(client.scan(),qPrintable(client.errorString()));
        QString error;const auto storage=iiSocietyContainer::SharedStorage::open(clientRoot.path(),&error);
        CTEST_CHECK_MESSAGE(storage.has_value(),qPrintable(error));
        const auto classification=storage->fileInformation(iiSocietyContainer::StoreSection::Files,"recover.txt",&error).value("classification").toObject();
        CTEST_COMPARE(classification.value("status").toString(),QString("ready"));
        CTEST_COMPARE(classification.value("metadata").toObject().value("title").toString(),QString("Recovered host title"));
        CTEST_COMPARE(get(clientRoot.filePath(native)),payload);
    }
    // The host compares both original and companion revisions before it
    // creates a durable proposal; a digest is never account authentication.
    void hostClassificationProposalRejectsStaleBases() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-proposal-host-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        const QString path="files/proposal.txt",native="Files/proposal.txt";const QByteArray payload("host original");put(root.filePath(native),payload);
        iiFileProvider::DirectoryMetadataIndex owner(std::filesystem::path(root.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::Create);
        const auto before=owner.observeAsset(native.toStdString());
        Replica host;CTEST_CHECK(host.open(root.path(),QString(64,'a')));CTEST_CHECK(host.scan());
        const auto asset=host.objectMetadata(path),document=host.objectMetadata(path+".iisacc.json");
        auto edited=QJsonDocument::fromJson(QByteArray::fromStdString(before)).object();
        auto metadata=edited.value("metadata").toObject();metadata.insert("title","Proposed");edited.insert("metadata",metadata);edited.insert("revision",2);
        const auto candidate=QJsonDocument(edited).toJson(QJsonDocument::Compact);
        const auto operation=[&](const QJsonObject &request) {
            const auto decoded=QByteArray::fromBase64(request.value("candidate").toString().toLatin1());
            const auto candidateHash=QString::fromLatin1(QCryptographicHash::hash(decoded,QCryptographicHash::Sha256).toHex());
            const QJsonObject fields{{"scope",QString(64,'a')},{"container",request.value("container")},{"authority",request.value("authority")},
                {"path",request.value("path")},{"assetRevision",request.value("assetRevision")},
                {"documentRevision",request.value("documentRevision")},{"candidateHash",candidateHash}};
            return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(fields).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex());
        };
        QJsonObject request{{"action","classification.propose"},{"container",host.containerId()},{"authority",host.replicaId()},
            {"path",path},{"assetRevision",asset.value("revision")},{"documentRevision",document.value("revision")},
            {"assetHash",asset.value("hash")},{"documentHash",document.value("hash")},{"assetSize",asset.value("size")},
            {"documentSize",document.value("size")},{"candidate",QString::fromLatin1(candidate.toBase64())}};
        request.insert("operation",operation(request));
        auto stale=request;stale.insert("assetRevision",QString(64,'f'));stale.insert("operation",operation(stale));
        auto response=host.handle("client",stale);CTEST_CHECK(!response.value("ok").toBool());
        CTEST_COMPARE(response.value("error").toString(),QString("classification_proposal_stale"));
        auto different=request;different.insert("documentHash",QString(64,'0'));
        response=host.handle("client",different);CTEST_CHECK(!response.value("ok").toBool());
        CTEST_COMPARE(response.value("error").toString(),QString("classification_proposal_stale"));
        auto wrong=request;wrong.insert("authority",QUuid::createUuid().toString(QUuid::WithoutBraces));
        response=host.handle("client",wrong);CTEST_CHECK(!response.value("ok").toBool());
        CTEST_COMPARE(response.value("error").toString(),QString("invalid_classification_proposal"));
        auto invalid=request;invalid.insert("candidate",QString::fromLatin1(QByteArray("invalid document").toBase64()));
        invalid.insert("operation",operation(invalid));response=host.handle("client",invalid);CTEST_CHECK(!response.value("ok").toBool());
        CTEST_COMPARE(response.value("error").toString(),QString("invalid_classification_proposal"));
        CTEST_COMPARE(get(root.filePath(native)),payload);CTEST_COMPARE(get(root.filePath(native+".iisacc.json")),QByteArray::fromStdString(before));
        CTEST_CHECK(!iiFileProvider::DirectoryMetadataIndex::hostMetadataEditsPending(std::filesystem::path(root.path().toStdU16String())));
#ifdef Q_OS_WIN
        // Hold the same identity lock as a publisher of :iisacc.presentation.
        // A valid proposal must not start a durable edit under this owner.
        std::promise<void> acquired,release;
        auto released=release.get_future();
        const auto sourcePath=std::filesystem::path(root.filePath(native).toStdU16String());
        auto publisher=std::async(std::launch::async,[&] {
            iiFileProvider::native::SourceAccess writing(sourcePath);
            std::unique_lock publishing(writing);
            acquired.set_value();
            return released.wait_for(std::chrono::milliseconds(1200)) == std::future_status::timeout;
        });
        CTEST_CHECK(acquired.get_future().wait_for(std::chrono::seconds(5))==std::future_status::ready);
#endif
        const auto accepted=host.handle("client",request);
#ifdef Q_OS_WIN
        release.set_value();
        CTEST_CHECK_MESSAGE(publisher.get(),"host publication raced the native preview writer");
#endif
        CTEST_CHECK_MESSAGE(accepted.value("ok").toBool(),qPrintable(QString::fromUtf8(QJsonDocument(accepted).toJson(QJsonDocument::Compact))));
        CTEST_CHECK(!accepted.value("documentRevision").toString().isEmpty());
        CTEST_COMPARE(get(root.filePath(native+".iisacc.json")),candidate);CTEST_COMPARE(get(root.filePath(native)),payload);
        CTEST_CHECK(host.handle("client",request)==accepted);
        {
            Controller endpoint({});endpoint.open(root.path(),QString(64,'a'));CTEST_WAIT_VERIFY(endpoint.available(),20000);
            endpoint.setPeers({"trusted"},{});
            const QJsonObject envelope{{"op","society.sync"},{"protocol",2},{"namespaceVersion",1},
                {"scope",QString(64,'a')},{"token",QUuid::createUuid().toString(QUuid::WithoutBraces)},{"message",request}};
            CTEST_COMPARE(endpoint.handle("other",envelope).value("error").toString(),QString("sync_peer_not_authorized"));
            auto otherScope=envelope;otherScope.insert("scope",QString(64,'b'));
            CTEST_COMPARE(endpoint.handle("trusted",otherScope).value("error").toString(),QString("sync_peer_not_authorized"));
            CTEST_CHECK(endpoint.handle("trusted",envelope).value("pending").toBool());
            QJsonObject routed;CTEST_WAIT_VERIFY(([&] {const auto reply=endpoint.handle("trusted",envelope);
                if(!reply.value("result").isObject())return false;routed=reply.value("result").toObject();return true;})(),20000);
            CTEST_CHECK_MESSAGE(routed==accepted,qPrintable(QString::fromUtf8(QJsonDocument(routed).toJson(QJsonDocument::Compact))));
            endpoint.closeAndWait();
        }
    }
    // Exercise both sides of the host journal commit using only a disposable
    // container: a published intent before commit and a durable receipt before
    // the provider archive was made visible.
    void interruptedHostClassificationProposalRecoversIdempotently() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-host-recovery-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        const QString path="files/resume.txt",native="Files/resume.txt";const QByteArray payload("host original");put(root.filePath(native),payload);
        const auto nativeRoot=std::filesystem::path(root.path().toStdU16String());
        iiFileProvider::DirectoryMetadataIndex owner(nativeRoot,iiFileProvider::DirectoryMetadataIndex::Access::Create);
        const auto before=owner.observeAsset(native.toStdString());
        Replica host;CTEST_CHECK(host.open(root.path(),QString(64,'a')));CTEST_CHECK(host.scan());
        const auto asset=host.objectMetadata(path),document=host.objectMetadata(path+".iisacc.json");
        const auto original=owner.inspectAsset(native.toStdString());
        auto edited=QJsonDocument::fromJson(QByteArray::fromStdString(before)).object();
        auto metadata=edited.value("metadata").toObject();metadata.insert("title","Recovered proposal");edited.insert("metadata",metadata);edited.insert("revision",2);
        const auto candidate=QJsonDocument(edited).toJson(QJsonDocument::Compact);
        const auto hash=[](const QByteArray &value) {return QString::fromLatin1(QCryptographicHash::hash(value,QCryptographicHash::Sha256).toHex());};
        const auto encoded=[](const QJsonObject &value) {return QJsonDocument(value).toJson(QJsonDocument::Compact);};
        QJsonObject request{{"action","classification.propose"},{"container",host.containerId()},{"authority",host.replicaId()},
            {"path",path},{"assetRevision",asset.value("revision")},{"documentRevision",document.value("revision")},
            {"assetHash",asset.value("hash")},{"documentHash",document.value("hash")},{"assetSize",asset.value("size")},
            {"documentSize",document.value("size")},{"candidate",QString::fromLatin1(candidate.toBase64())}};
        const auto operation=hash(encoded({{"scope",QString(64,'a')},{"container",host.containerId()},{"authority",host.replicaId()},
            {"path",path},{"assetRevision",asset.value("revision")},{"documentRevision",document.value("revision")},{"candidateHash",hash(candidate)}}));
        request.insert("operation",operation);
        const auto context=hash(encoded({{"scope",QString(64,'a')},{"container",host.containerId()},{"authority",host.replicaId()}}));
        const QJsonObject evidence{{"request",request},{"expected",QString::fromStdString(before)},{"context",context},
            {"identity",QString::fromStdString(original.identity)},{"version",QString::fromStdString(original.contentVersion)},
            {"size",QString::number(qulonglong(original.size))}};
        host.close();const auto connection=QStringLiteral("classification-host-interruption-fixture");
        {
            auto database=QSqlDatabase::addDatabase("QSQLITE",connection);database.setDatabaseName(root.filePath(".society-sync/journal.sqlite"));CTEST_CHECK(database.open());
            QSqlQuery query(database);CTEST_CHECK(query.exec("CREATE TABLE IF NOT EXISTS sync_classification_host_edits(operation TEXT PRIMARY KEY,evidence BLOB NOT NULL,status TEXT NOT NULL,receipt TEXT NOT NULL,revision TEXT NOT NULL)"));
            query.prepare("INSERT INTO sync_classification_host_edits(operation,evidence,status,receipt,revision) VALUES(?,?,'prepared','','')");
            query.addBindValue(operation);query.addBindValue(encoded(evidence));CTEST_CHECK_MESSAGE(query.exec(),qPrintable(query.lastError().text()));database.close();
        }
        QSqlDatabase::removeDatabase(connection);
        iiFileProvider::HostMetadataEditRequest edit;edit.asset=native.toStdString();edit.operation=operation.toStdString();edit.context=context.toStdString();
        edit.expected=before;edit.document=candidate.toStdString();edit.original=original;edit.action=iiFileProvider::HostMetadataEditRequest::Action::Prepare;
        CTEST_CHECK(owner.hostMetadataEdit(edit).phase==iiFileProvider::HostMetadataEditResult::Phase::Prepared);
        edit.action=iiFileProvider::HostMetadataEditRequest::Action::Publish;
        CTEST_CHECK(owner.hostMetadataEdit(edit).phase==iiFileProvider::HostMetadataEditResult::Phase::Published);
        CTEST_CHECK_MESSAGE(host.open(root.path(),QString(64,'a')),qPrintable(host.errorString()));
        const auto accepted=host.handle("client",request);CTEST_CHECK(accepted.value("ok").toBool());
        const auto head=host.namespaceState().value("head");CTEST_CHECK(!head.toString().isEmpty());
        CTEST_COMPARE(get(root.filePath(native)),payload);CTEST_COMPARE(get(root.filePath(native+".iisacc.json")),candidate);
        host.close();
        const auto addressHash=hash(native.toUtf8()).toStdString();
        const auto control=nativeRoot/".iisacc-file-provider";
        std::filesystem::rename(control/"host-edit-history"/addressHash/operation.toStdString(),control/"host-edit-active"/addressHash);
        {
            auto database=QSqlDatabase::addDatabase("QSQLITE",connection);database.setDatabaseName(root.filePath(".society-sync/journal.sqlite"));CTEST_CHECK(database.open());
            QSqlQuery query(database);query.prepare("UPDATE sync_classification_host_edits SET status='committed' WHERE operation=?");query.addBindValue(operation);
            CTEST_CHECK(query.exec() && query.numRowsAffected()==1);database.close();
        }
        QSqlDatabase::removeDatabase(connection);
        CTEST_CHECK_MESSAGE(host.open(root.path(),QString(64,'a')),qPrintable(host.errorString()));
        CTEST_COMPARE(host.namespaceState().value("head"),head);
        CTEST_CHECK(host.handle("client",request)==accepted);
        CTEST_CHECK(!iiFileProvider::DirectoryMetadataIndex::hostMetadataEditsPending(nativeRoot));
        CTEST_COMPARE(get(root.filePath(native)),payload);CTEST_COMPARE(get(root.filePath(native+".iisacc.json")),candidate);
    }
    // A maximal companion and a maximally escaped valid-length path must
    // fit every existing request envelope without raising any size limits.
    void classificationProposalFitsTransportBounds() {
        QStringList components;for(int i=0;i<16;++i)components.append(QString(217,QChar(0x1f)));
        const auto path=QStringLiteral("files/")+components.join('/');CTEST_CHECK(path.size()<=3500);
        const auto candidate=QByteArray(256*1024,'a').toBase64();
        const auto uuid=QUuid::createUuid().toString(QUuid::WithoutBraces),hash=QString(64,'a');
        const QJsonObject request{{"action","classification.propose"},{"container",uuid},{"authority",uuid},{"path",path},
            {"assetRevision",hash},{"documentRevision",hash},{"assetHash",hash},{"documentHash",hash},
            {"assetSize","9007199254740991"},{"documentSize","262144"},{"candidate",QString::fromLatin1(candidate)},{"operation",hash}};
        const QJsonObject envelope{{"op","society.sync"},{"protocol",2},{"namespaceVersion",1},{"scope",hash},{"token",uuid},{"message",request}};
        const QJsonObject wire{{"type","request"},{"id",uuid},{"peerId",QString(128,'p')},{"timeoutMs",120000},{"payload",envelope}};
        CTEST_CHECK(QJsonDocument(request).toJson(QJsonDocument::Compact).size()<=400000);
        CTEST_CHECK(QJsonDocument(envelope).toJson(QJsonDocument::Compact).size()<=410000);
        CTEST_CHECK(QJsonDocument(wire).toJson(QJsonDocument::Compact).size()<=1024*1024);
    }
    // An older host must not make a staged edit look synchronized merely
    // because it supports the earlier read-only classification assertion.
    void pendingEditWaitsForAHostWithEditProtocol() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-old-host-XXXXXX.societycontainer")));
        QTemporaryDir clientRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-old-client-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
        const QString native="Files/pending.txt";put(hostRoot.filePath(native),"original");
        iiFileProvider::DirectoryMetadataIndex owner(std::filesystem::path(hostRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::Create);
        (void)owner.observeAsset(native.toStdString());
        Replica host,client;CTEST_CHECK(host.open(hostRoot.path(),QString(64,'a')));CTEST_CHECK(client.open(clientRoot.path(),QString(64,'a')));cycle(client,host);
        iiFileProvider::DirectoryMetadataIndex receiver(std::filesystem::path(clientRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::ReadWrite);
        const auto before=receiver.read(native.toStdString());CTEST_CHECK(before.has_value());
        auto edited=QJsonDocument::fromJson(QByteArray::fromStdString(*before)).object();auto metadata=edited.value("metadata").toObject();
        metadata.insert("title","Pending edit");edited.insert("metadata",metadata);edited.insert("revision",2);
        iiFileProvider::ReplicaEditRequest draft;draft.asset=native.toStdString();draft.action=iiFileProvider::ReplicaEditRequest::Action::Stage;
        draft.expected=*before;draft.document=QJsonDocument(edited).toJson(QJsonDocument::Compact).toStdString();
        CTEST_CHECK(receiver.replicaEdit(draft).applicable);
        Synchronizer sync(&client);helper_ctest::SignalRecorder completed(&sync,&Synchronizer::finished);bool submitted=false;
        connect(&sync,&Synchronizer::requestReady,&sync,[&](const QString &id,const QString &,const QJsonObject &wire) {
            const auto request=wire.value("message").toObject();auto reply=host.handle("client",request);
            if(request.value("action")=="describe")reply.remove("classificationEditVersion");
            if(request.value("action")=="classification.propose")submitted=true;
            sync.receive(id,{{"ok",true},{"result",reply}});
        });
        CTEST_CHECK(sync.start("host"));CTEST_WAIT_COMPARE_TIMEOUT(completed.size(),1,20000);
        CTEST_CHECK(!completed[0][1].toBool());CTEST_COMPARE(completed[0][2].toString(),QString("classification_edit_protocol_required"));
        CTEST_CHECK(!submitted);draft.action=iiFileProvider::ReplicaEditRequest::Action::Inspect;
        CTEST_CHECK(receiver.replicaEdit(draft).found);CTEST_CHECK(receiver.read(native.toStdString())==*before);
    }
    // Concurrent offline edits share the same base. Once the first is
    // committed, the other draft remains recoverable rather than overwriting it.
    void concurrentClassificationDraftsPreserveTheLosingEdit() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-conflict-host-XXXXXX.societycontainer")));
        QTemporaryDir firstRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-conflict-first-XXXXXX.societycontainer")));
        QTemporaryDir secondRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-conflict-second-XXXXXX.societycontainer")));
        for(const auto &root:{hostRoot.path(),firstRoot.path(),secondRoot.path()})CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root));
        const QString native="Files/conflict.txt";const QByteArray payload("same original");put(hostRoot.filePath(native),payload);
        iiFileProvider::DirectoryMetadataIndex owner(std::filesystem::path(hostRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::Create);
        (void)owner.observeAsset(native.toStdString());
        Replica host,first,second;CTEST_CHECK(host.open(hostRoot.path(),QString(64,'a')));CTEST_CHECK(first.open(firstRoot.path(),QString(64,'a')));
        CTEST_CHECK(second.open(secondRoot.path(),QString(64,'a')));cycle(first,host,nullptr,"first");cycle(second,host,nullptr,"second");
        const auto stage=[&](const QString &root,const QString &title) {
            iiFileProvider::DirectoryMetadataIndex index(std::filesystem::path(root.toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::ReadWrite);
            const auto old=index.read(native.toStdString());CTEST_CHECK(old.has_value());
            auto document=QJsonDocument::fromJson(QByteArray::fromStdString(*old)).object();auto metadata=document.value("metadata").toObject();
            metadata.insert("title",title);document.insert("metadata",metadata);document.insert("revision",2);
            iiFileProvider::ReplicaEditRequest request;request.action=iiFileProvider::ReplicaEditRequest::Action::Stage;request.asset=native.toStdString();
            request.expected=*old;request.document=QJsonDocument(document).toJson(QJsonDocument::Compact).toStdString();
            CTEST_CHECK(index.replicaEdit(request).applicable);return request.document;
        };
        (void)stage(firstRoot.path(),"First accepted");const auto losing=stage(secondRoot.path(),"Second retained");
        cycle(first,host,nullptr,"first");
        Synchronizer sync(&second);helper_ctest::SignalRecorder completed(&sync,&Synchronizer::finished);
        connect(&sync,&Synchronizer::requestReady,&sync,[&](const QString &id,const QString &,const QJsonObject &wire) {
            sync.receive(id,{{"ok",true},{"result",host.handle("second",wire.value("message").toObject())}});
        });
        CTEST_CHECK(sync.start("host"));CTEST_WAIT_COMPARE_TIMEOUT(completed.size(),1,20000);
        CTEST_CHECK(!completed[0][1].toBool());CTEST_COMPARE(completed[0][2].toString(),QString("classification_edit_requires_reconciliation"));
        iiFileProvider::DirectoryMetadataIndex receiver(std::filesystem::path(secondRoot.path().toStdU16String()),iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
        iiFileProvider::ReplicaEditRequest inspect;inspect.action=iiFileProvider::ReplicaEditRequest::Action::Inspect;inspect.asset=native.toStdString();
        const auto retained=receiver.replicaEdit(inspect);CTEST_CHECK(retained.found && !retained.applicable && retained.document==losing);
        const auto confirmed=receiver.read(native.toStdString());CTEST_CHECK(confirmed.has_value());
        const auto value=QJsonDocument::fromJson(QByteArray::fromStdString(*confirmed)).object();
        CTEST_COMPARE(value.value("metadata").toObject().value("title").toString(),QString("First accepted"));
        CTEST_COMPARE(get(hostRoot.filePath(native)),payload);CTEST_COMPARE(get(secondRoot.filePath(native)),payload);
    }
    // A host-owned classification must remain usable on distinct native files,
    // converge after an edit, and never transfer to a replacement at the same
    // path. The three replicas and every file are isolated test resources.
    void classifiedFilesRemainOwnedAcrossDevicesAndEdits() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-host-XXXXXX.societycontainer")));
        QTemporaryDir firstRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-first-XXXXXX.societycontainer")));
        QTemporaryDir secondRoot((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/classification-second-XXXXXX.societycontainer")));
        CTEST_CHECK(hostRoot.isValid()); CTEST_CHECK(firstRoot.isValid()); CTEST_CHECK(secondRoot.isValid());
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(firstRoot.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(secondRoot.path()));
        const auto asset = QStringLiteral("Files/classified.txt");
        const std::string address = "Files/classified.txt";
        const QByteArray payload("classified original bytes");
        put(hostRoot.filePath(asset), payload);
        const auto nativeRoot = [](const QString &root) { return std::filesystem::path(root.toStdU16String()); };
        std::string hostIdentity;
        {
            iiFileProvider::DirectoryMetadataIndex index(nativeRoot(hostRoot.path()), iiFileProvider::DirectoryMetadataIndex::Access::Create);
            const auto initial = index.observeAsset(address);
            auto document = QJsonDocument::fromJson(QByteArray::fromStdString(initial)).object();
            auto metadata = document.value("metadata").toObject(); metadata.insert("title", "Original title");
            document.insert("metadata", metadata); document.insert("revision", 2);
            index.put(address, QJsonDocument(document).toJson(QJsonDocument::Compact).toStdString(), initial);
            hostIdentity = index.inspectAsset(address).identity;
        }
        const auto classification = [](const QString &root) {
            QString error; const auto storage = iiSocietyContainer::SharedStorage::open(root, &error);
            CTEST_CHECK_MESSAGE(storage.has_value(), qPrintable(error));
            const auto information = storage->fileInformation(iiSocietyContainer::StoreSection::Files, "classified.txt", &error);
            CTEST_CHECK_MESSAGE(!information.isEmpty(), qPrintable(error));
            return information.value("classification").toObject();
        };
        const auto title = [](const QJsonObject &value) { return value.value("metadata").toObject().value("title").toString(); };
        const auto original = classification(hostRoot.path());
        CTEST_COMPARE(original.value("status").toString(), QString("ready")); CTEST_COMPARE(title(original), QString("Original title"));
        Replica host, first, second;
        CTEST_CHECK(host.open(hostRoot.path(), QString(64, 'a')));
        CTEST_CHECK(first.open(firstRoot.path(), QString(64, 'a')));
        CTEST_CHECK(second.open(secondRoot.path(), QString(64, 'a')));
        cycle(first, host, nullptr, "first"); cycle(second, host, nullptr, "second");
        CTEST_COMPARE(get(firstRoot.filePath(asset)), payload); CTEST_COMPARE(get(secondRoot.filePath(asset)), payload);
        const auto firstInfo = classification(firstRoot.path()), secondInfo = classification(secondRoot.path());
        CTEST_COMPARE(firstInfo.value("status").toString(), QString("ready")); CTEST_COMPARE(title(firstInfo), QString("Original title"));
        CTEST_COMPARE(secondInfo.value("status").toString(), QString("ready")); CTEST_COMPARE(title(secondInfo), QString("Original title"));
        {
            iiFileProvider::DirectoryMetadataIndex firstIndex(nativeRoot(firstRoot.path()), iiFileProvider::DirectoryMetadataIndex::Access::ReadWrite);
            iiFileProvider::DirectoryMetadataIndex secondIndex(nativeRoot(secondRoot.path()), iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
            const auto firstIdentity = firstIndex.inspectAsset(address).identity;
            const auto secondIdentity = secondIndex.inspectAsset(address).identity;
            CTEST_CHECK(!hostIdentity.empty() && !firstIdentity.empty() && !secondIdentity.empty());
            CTEST_CHECK(hostIdentity != firstIdentity && hostIdentity != secondIdentity && firstIdentity != secondIdentity);
            const auto before = firstIndex.read(address); CTEST_CHECK(before.has_value());
            auto document = QJsonDocument::fromJson(QByteArray::fromStdString(*before)).object();
            auto metadata = document.value("metadata").toObject(); metadata.insert("title", "Edited on first device");
            document.insert("metadata", metadata); document.insert("revision", document.value("revision").toInt() + 1);
            iiFileProvider::ReplicaEditRequest edit; edit.action=iiFileProvider::ReplicaEditRequest::Action::Stage;
            edit.asset=address; edit.expected=*before;
            edit.document=QJsonDocument(document).toJson(QJsonDocument::Compact).toStdString();
            const auto staged=firstIndex.replicaEdit(edit); CTEST_CHECK(staged.found && staged.applicable && staged.base.has_value());
        }
        cycle(first, host, nullptr, "first"); cycle(second, host, nullptr, "second"); cycle(first, host, nullptr, "first");
        CTEST_COMPARE(title(classification(hostRoot.path())), QString("Edited on first device"));
        CTEST_COMPARE(title(classification(secondRoot.path())), QString("Edited on first device"));
        CTEST_COMPARE(get(hostRoot.filePath(asset)), payload); CTEST_COMPARE(get(secondRoot.filePath(asset)), payload);
        const auto settledHead = host.namespaceState().value("head");
        cycle(first, host, nullptr, "first"); cycle(second, host, nullptr, "second");
        CTEST_COMPARE(host.namespaceState().value("head"), settledHead);
        put(firstRoot.filePath("Files/replacement.tmp"), "different file");
        CTEST_CHECK(QFile::remove(firstRoot.filePath(asset)));
        CTEST_CHECK(QFile::rename(firstRoot.filePath("Files/replacement.tmp"), firstRoot.filePath(asset)));
        CTEST_CHECK(classification(firstRoot.path()).value("status").toString() != "ready");
        CTEST_COMPARE(get(firstRoot.filePath(asset)), QByteArray("different file"));
    }
};

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    if (argc == 3 && QString::fromLocal8Bit(argv[1]) == "--prepare-preview") {
        try {
            const auto path = std::filesystem::path(QString::fromLocal8Bit(argv[2]).toStdU16String());
            iiFileProvider::native::Presentation::removeCompanion(path);
            (void)iiFileProvider::native::Presentation::prepare(path); return 0;
        }
        catch (...) { return 2; }
    }
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    ClassificationTests tests;
    struct FlushDeferredDeletes {
        ~FlushDeferredDeletes() { QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete); }
    };
    runner.run("pendingHostClassificationIsNotScannedOrServed", [&] { FlushDeferredDeletes cleanup; tests.pendingHostClassificationIsNotScannedOrServed(); });
    runner.run("hostTombstonePreservesBoundAssetAndPendingDraft", [&] { FlushDeferredDeletes cleanup; tests.hostTombstonePreservesBoundAssetAndPendingDraft(); });
    runner.run("earlierOwnClassificationReceiptDoesNotBlockNewFiles", [&] { FlushDeferredDeletes cleanup; tests.earlierOwnClassificationReceiptDoesNotBlockNewFiles(); });
    runner.run("genericUploadCannotOverwriteHostClassification", [&] { FlushDeferredDeletes cleanup; tests.genericUploadCannotOverwriteHostClassification(); });
    runner.run("genericDownloadCannotOverwriteBoundClassification", [&] { FlushDeferredDeletes cleanup; tests.genericDownloadCannotOverwriteBoundClassification(); });
    runner.run("identicalRetainedFilesDoNotAcquireReplicaClassification", [&] { FlushDeferredDeletes cleanup; tests.identicalRetainedFilesDoNotAcquireReplicaClassification(); });
    runner.run("alteredClassificationProofCannotBeAdopted", [&] { FlushDeferredDeletes cleanup; tests.alteredClassificationProofCannotBeAdopted(); });
    runner.run("cancelledClassificationVerificationDoesNotBind", [&] { FlushDeferredDeletes cleanup; tests.cancelledClassificationVerificationDoesNotBind(); });
#ifdef Q_OS_WIN
    runner.run("previewDuringBinding:unchanged", [&] { FlushDeferredDeletes cleanup; tests.previewDuringBinding(ClassificationTests::Change::Preview); });
    runner.run("previewDuringBinding:replaced", [&] { FlushDeferredDeletes cleanup; tests.previewDuringBinding(ClassificationTests::Change::IdenticalCopy); });
    runner.run("previewDuringBinding:edited", [&] { FlushDeferredDeletes cleanup; tests.previewDuringBinding(ClassificationTests::Change::Edited); });
    runner.run("previewDuringBinding:beforeProof", [&] { FlushDeferredDeletes cleanup; tests.previewDuringBinding(ClassificationTests::Change::BeforeProof); });
#endif
    runner.run("delayedClassificationSurvivesExternalPreview", [&] { FlushDeferredDeletes cleanup; tests.delayedClassificationSurvivesExternalPreview(false); });
    runner.run("identicalReplacementCannotReuseHostInstallation", [&] { FlushDeferredDeletes cleanup; tests.delayedClassificationSurvivesExternalPreview(true); });
    runner.run("hostClassificationBindingRequiresVerifiedCommittedOwners", [&] { FlushDeferredDeletes cleanup; tests.hostClassificationBindingRequiresVerifiedCommittedOwners(); });
    runner.run("classifiedOnDemandFileRetainsItsVerifiedMetadata", [&] { FlushDeferredDeletes cleanup; tests.classifiedOnDemandFileRetainsItsVerifiedMetadata(); });
    runner.run("hostClassificationEditRebindsAnUneditedReceiver", [&] { FlushDeferredDeletes cleanup; tests.hostClassificationEditRebindsAnUneditedReceiver(); });
    runner.run("alteredHostUpdateProofPreservesPriorClassification", [&] { FlushDeferredDeletes cleanup; tests.alteredHostUpdateProofPreservesPriorClassification(); });
    runner.run("interruptedClassificationRebindResumesBeforeScanning", [&] { FlushDeferredDeletes cleanup; tests.interruptedClassificationRebindResumesBeforeScanning(); });
#ifdef Q_OS_WIN
    runner.run("changedOriginalDuringRebindStaysPending", [&] { FlushDeferredDeletes cleanup; tests.interruptedClassificationRebindResumesBeforeScanning(true); });
#endif
    runner.run("hostClassificationProposalRejectsStaleBases", [&] { FlushDeferredDeletes cleanup; tests.hostClassificationProposalRejectsStaleBases(); });
    runner.run("interruptedHostClassificationProposalRecoversIdempotently", [&] { FlushDeferredDeletes cleanup; tests.interruptedHostClassificationProposalRecoversIdempotently(); });
    runner.run("classificationProposalFitsTransportBounds", [&] { FlushDeferredDeletes cleanup; tests.classificationProposalFitsTransportBounds(); });
    runner.run("pendingEditWaitsForAHostWithEditProtocol", [&] { FlushDeferredDeletes cleanup; tests.pendingEditWaitsForAHostWithEditProtocol(); });
    runner.run("concurrentClassificationDraftsPreserveTheLosingEdit", [&] { FlushDeferredDeletes cleanup; tests.concurrentClassificationDraftsPreserveTheLosingEdit(); });
    runner.run("classifiedFilesRemainOwnedAcrossDevicesAndEdits", [&] { FlushDeferredDeletes cleanup; tests.classifiedFilesRemainOwnedAcrossDevicesAndEdits(); });
    return runner.result();
}
