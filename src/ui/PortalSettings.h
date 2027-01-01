#pragma once
#include <QDBusMessage>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QVariant>

class QDBusPendingCallWatcher;

namespace putgd {
// The XDG desktop portal's Settings for the namespaces the appearance needs
// (#60): a snapshot at startup and when the portal appears, plus live changes.
class PortalSettings final:public QObject {
 Q_OBJECT
public:
 explicit PortalSettings(bool forFirstWindow,QObject* parent=nullptr);
 QVariant value(const QString& group,const QString& key)const{return values_.value(group+'\n'+key);}
signals:
 void changed();
private slots:
 void settingChanged(const QDBusMessage& message);
private:
 void readAsync();
 bool applySnapshot(const QDBusMessage& reply);
 QDBusPendingCallWatcher* pendingRead_=nullptr;
 QSet<QString> changedDuringRead_;
 QHash<QString,QVariant> values_;
};
}
