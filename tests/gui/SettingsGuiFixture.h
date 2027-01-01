#pragma once

#include "ui/MainWindow.h"
#include "ui/SettingsWindow.h"
#include "fixtures/UiSessionFixture.h"
#include "fixtures/Waits.h"
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QFile>
#include <QFormLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QTemporaryDir>

using namespace putgd;using namespace putgd::test;
namespace {
// Three S3 destinations: development-s3 is the capture default, clipboard is an exception to synthetic-third.
inline QJsonObject threeDestinations(){
 auto doc=Settings::developmentTemplate();auto profiles=doc["profiles"].toArray();
 for(const auto& [id,label]:QList<QPair<QString,QString>>{{"synthetic-alternate","Synthetic alternate"},{"synthetic-third","Synthetic third"}}){auto profile=profiles.first().toObject();profile["id"]=id;profile["label"]=label;profile["credentials"]=QJsonObject{{"mode","keychain"},{"reference","putgd/"+id}};profiles.append(profile);}
 doc["profiles"]=profiles;doc["captureDefaults"]=QJsonObject{{"destination","upload"},{"profileId","development-s3"},{"publicationMode","default"}};
 auto actions=doc["actions"].toObject();for(const auto& name:Settings::actionNames()){auto action=actions[name].toObject();action["destination"]=name=="clipboard"?"upload":"default";action["profileId"]=name=="clipboard"?QJsonValue("synthetic-third"):QJsonValue(QJsonValue::Null);actions[name]=action;}doc["actions"]=actions;return doc;
}
inline QStringList profileIds(const QJsonObject& document){QStringList ids;for(const auto& p:document["profiles"].toArray())ids.append(p.toObject()["id"].toString());return ids;}
// The first row of a shown form that is drawn over the row above it or is lower than its own minimum. Empty when there is none.
inline QString overlappingRows(const QWidget& window){
 for(auto* form:window.findChildren<QFormLayout*>()){if(!form->parentWidget()||!form->parentWidget()->isVisible())continue;int end=INT_MIN;
  for(int row=0;row<form->rowCount();++row){int top=INT_MAX,bottom=INT_MIN;bool low=false;QStringList said;
   for(const auto role:{QFormLayout::LabelRole,QFormLayout::FieldRole}){auto* item=form->itemAt(row,role);auto* widget=item?item->widget():nullptr;if(!widget||!widget->isVisible())continue;
    top=qMin(top,widget->y());bottom=qMax(bottom,widget->y()+widget->height());low|=widget->height()<widget->minimumHeight();said.append(widget->objectName());
    for(auto* label:widget->findChildren<QLabel*>())if(!label->text().isEmpty())said.append(label->text());}
   if(top==INT_MAX)continue;
   if(top<end||low)return QString("%1 from %2 to %3, previous row ends at %4").arg(said.join('/')).arg(top).arg(bottom).arg(end);
   end=bottom;}}
 return {};
}
}
