#include "LoginStartup.h"
#include "core/AppImageInstall.h"
#include "core/SaveFile.h"
#include "LoginStartScript.h"
#include <QDir>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <unistd.h>
#include "putgd/strings/resident.h"
namespace putgd {
namespace {
QString desktopQuoted(QString value) {
 value.replace("\\","\\\\");value.replace("\"","\\\"");value.replace("$","\\$");value.replace("`","\\`");value.replace("%","%%");
 // Desktop-string decoding happens before Exec command-line decoding.
 value.replace("\\","\\\\");value.replace("\t","\\t");
 return "\""+value+"\"";
}
QString shellQuoted(QString value) {return "'"+value.replace("'","'\\''")+"'";}
QString startupId(const QString& entry,const QString& configured) {
 return QString::fromLatin1(QCryptographicHash::hash((entry+'\n'+configured).toUtf8(),QCryptographicHash::Sha256).toHex());
}
// failure: the whole message when the file can't be saved.
Error commit(const QString& path,const QByteArray& bytes,QFile::Permissions permissions,const QString& failure) {
 constexpr auto shared=QFile::ReadGroup|QFile::WriteGroup|QFile::ExeGroup|QFile::ReadOther|QFile::WriteOther|QFile::ExeOther;
 QFile current(path);
 if(current.open(QIODevice::ReadOnly)&&current.size()<=64*1024&&current.readAll()==bytes&&
    current.permissions().testFlags(permissions)&&!(current.permissions()&shared))return {};
 current.close();
 QSaveFile file(path);file.setDirectWriteFallback(false);
 if(!file.open(QIODevice::WriteOnly)||!file.setPermissions(permissions)||file.write(bytes)!=bytes.size()||!putgd::commitSaved(file))return {"autostart_io",failure,{}};
 return {};
}
// Remove put.gd's own login script; never a file it did not write.
Error removeScript(const QString& path) {
 QFile script(path);
 if(!script.exists())return {};
 if(!script.open(QIODevice::ReadOnly)||script.size()>64*1024)return {"autostart_io",putgd::strings::resident::login_startup::cannot_read_login_startup_script(),{}};
 const auto managed=script.readAll().contains("\n# X-putgd-Managed=true\n");script.close();
 if(managed&&!script.remove())return {"autostart_io",putgd::strings::resident::login_startup::cannot_remove_login_startup_script(),{}};
 return {};
}
}
QString LoginStartup::appImageScriptPath(const QString& dataRoot) {return QDir(dataRoot).filePath("login/appimage-start.sh");}
QString LoginStartup::scriptPath(const QString& dataRoot) {return QDir(dataRoot).filePath("login/start.sh");}
Error LoginStartup::monitor(const QString& dataRoot,bool enabled) {
#ifdef Q_OS_LINUX
 const auto path=scriptPath(dataRoot);QFile script(path);
 if(!script.exists())return {};
 if(!script.open(QIODevice::ReadOnly)||script.size()>64*1024||!script.readAll().contains("\n# X-putgd-Managed=true\n"))
  return {"autostart_conflict",putgd::strings::resident::login_startup::login_startup_script_is_not(),{}};
 QProcess process;process.start("/bin/sh",{path,enabled?"--install-watch":"--stop-watch"});
 if(!process.waitForStarted(3000)||!process.waitForFinished(10000)) {
  process.kill();process.waitForFinished();return {"autostart_monitor",putgd::strings::resident::login_startup::cannot_configure_the_user_login(),{}};
 }
 if(process.exitStatus()!=QProcess::NormalExit||process.exitCode()!=0)
  return {"autostart_monitor",putgd::strings::resident::login_startup::cannot_configure_the_user_login(),{}};
#else
 Q_UNUSED(dataRoot);Q_UNUSED(enabled);
#endif
 return {};
}
Error LoginStartup::prepareMonitor(const QString& root,const QString& dataRoot,const QString& executable,bool enabled) {
#ifdef Q_OS_LINUX
 if(enabled) {
  const auto image=qEnvironmentVariable("APPIMAGE"),directory=qEnvironmentVariable("APPDIR");
  auto configured=executable;
  if(!image.isEmpty()&&!directory.isEmpty()&&QFileInfo(directory).isAbsolute()&&
     QDir::cleanPath(executable)==QDir::cleanPath(QDir(directory).filePath("usr/bin/putgd-launcher")))
   configured=QDir::cleanPath(QFileInfo(image).absoluteFilePath());
  const auto id=startupId(QDir(root).filePath("autostart/putgd.desktop"),configured);
  QFile script(scriptPath(dataRoot));
  if(script.open(QIODevice::ReadOnly)&&script.size()<=64*1024) {
   const auto bytes=script.readAll();
   if(bytes.contains("\n# X-putgd-Managed=true\n")&&bytes.contains(("\n# X-putgd-StartupId="+id+'\n').toUtf8()))return {};
  }
 }
#else
 Q_UNUSED(root);Q_UNUSED(executable);Q_UNUSED(enabled);
#endif
 return monitor(dataRoot,false);
}
QString LoginStartup::appImageUpdateInformation(const QString& path) {
 return appimage::readUpdateInformation(path);
}
Error LoginStartup::apply(const QString& root,const QString& dataRoot,const QString& executable,bool enabled) {
 const auto directory=QDir(root).filePath("autostart"),path=QDir(directory).filePath("putgd.desktop");
 const auto scriptPath=LoginStartup::scriptPath(dataRoot),legacyScript=appImageScriptPath(dataRoot);
 QFile existing(path);
 if(existing.exists()) {
  if(!existing.open(QIODevice::ReadOnly)||existing.size()>64*1024)return {"autostart_io",putgd::strings::resident::login_startup::cannot_read_login_startup_entry(),{}};
  if(!existing.readAll().contains("\nX-putgd-Managed=true\n"))return {"autostart_conflict",putgd::strings::resident::login_startup::an_existing_login_startup_entry(),{}};
  existing.close();
 }
 if(!enabled) {
  if(existing.exists()&&!existing.remove())return {"autostart_io",putgd::strings::resident::login_startup::cannot_remove_login_startup_entry(),{}};
  if(auto error=removeScript(scriptPath))return error;
  return removeScript(legacyScript);
 }
#ifndef Q_OS_LINUX
 if(!QFileInfo(executable).isAbsolute()||executable.contains('\n')||executable.contains('\r'))return {"autostart_io",putgd::strings::resident::login_startup::login_startup_an_absolute_executable(),{}};
 if(!QDir().mkpath(directory))return {"autostart_io",putgd::strings::resident::login_startup::cannot_create_login_startup_directory(),{}};
 const auto bytes=("[Desktop Entry]\nType=Application\nName=put.gd\nExec="+desktopQuoted(executable)+" --background\nTerminal=false\nX-putgd-Managed=true\n").toUtf8();
 return commit(path,bytes,QFile::ReadOwner|QFile::WriteOwner,putgd::strings::resident::login_startup::entry_not_saved());
#else
 QString configured=executable,information,kind="native";
 // An AppImage mount is temporary, and an update may write the next version
 // under a new name beside the image or remove it (#307). Persist a script that
 // starts the newest image beside the user's original one instead.
 const auto appImage=qEnvironmentVariable("APPIMAGE"),appDirectory=qEnvironmentVariable("APPDIR");
 const auto mountedLauncher=QDir(appDirectory).filePath("usr/bin/putgd-launcher");
 if(!appImage.isEmpty()&&!appDirectory.isEmpty()&&QFileInfo(appDirectory).isAbsolute()&&
    QDir::cleanPath(executable)==QDir::cleanPath(mountedLauncher)) {
  const QFileInfo image(appImage);
  if(!image.isAbsolute()||!image.isFile()||!image.isExecutable())return {"autostart_io",putgd::strings::resident::login_startup::login_startup_an_accessible_appimage(),{}};
  const auto imagePath=QDir::cleanPath(image.absoluteFilePath());
  if(imagePath.contains('\n')||imagePath.contains('\r')||!QFileInfo(scriptPath).isAbsolute()||scriptPath.contains('\n')||scriptPath.contains('\r'))
   return {"autostart_io",putgd::strings::resident::login_startup::login_startup_an_absolute_executable(),{}};
  configured=imagePath;information=appImageUpdateInformation(imagePath);kind="appimage";
 }
 if(kind=="native") {
  if(!QFileInfo(executable).isAbsolute()||executable.contains('\n')||executable.contains('\r'))return {"autostart_io",putgd::strings::resident::login_startup::login_startup_an_absolute_executable(),{}};
  if(!QFileInfo(executable).isFile()||!QFileInfo(executable).isExecutable())return {"autostart_io",putgd::strings::resident::login_startup::login_startup_an_accessible_executable(),{}};
 }
 if(!QFileInfo(scriptPath).isAbsolute()||scriptPath.contains('\n')||scriptPath.contains('\r'))return {"autostart_io",putgd::strings::resident::login_startup::login_startup_an_absolute_script(),{}};
 const auto id=startupId(path,configured);
 const QHash<QString,QString> values{{"CONFIGURED",shellQuoted(configured)},{"UPDATE_INFORMATION",shellQuoted(information)},
  {"KIND",shellQuoted(kind)},{"ENTRY",shellQuoted(path)},{"SCRIPT",shellQuoted(scriptPath)},
  {"ID",id},{"WATCH_UNIT",shellQuoted("putgd-login-startup-"+id)},{"USER_RUNTIME",shellQuoted(QStringLiteral("/run/user/%1").arg(::getuid()))}};
 const auto source=QString::fromUtf8(putgdLoginStartScript);
 QString script;qsizetype position=0;
 static const QRegularExpression placeholder("__PUTGD_([A-Z_]+)__");
 auto matches=placeholder.globalMatch(source);
 while(matches.hasNext()) {
  const auto match=matches.next();script+=source.mid(position,match.capturedStart()-position)+values.value(match.captured(1));
  position=match.capturedEnd();
 }
 script+=source.mid(position);
 QFile previous(scriptPath);
 if(previous.exists()&&(!previous.open(QIODevice::ReadOnly)||previous.size()>64*1024||!previous.readAll().contains("\n# X-putgd-Managed=true\n")))
  return {"autostart_conflict",putgd::strings::resident::login_startup::an_existing_login_startup_script(),{}};
 previous.close();
 if(!QDir().mkpath(QFileInfo(scriptPath).path()))return {"autostart_io",putgd::strings::resident::login_startup::cannot_create_login_startup_script(),{}};
 if(auto error=commit(scriptPath,script.toUtf8(),QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner,putgd::strings::resident::login_startup::script_not_saved()))return error;
 if(!QDir().mkpath(directory))return {"autostart_io",putgd::strings::resident::login_startup::cannot_create_login_startup_directory(),{}};
 // No TryExec: an absent installation must still run the user-scoped cleanup
 // at the next login. The shell and this script survive package removal.
 const auto entry="[Desktop Entry]\nType=Application\nName=put.gd\nExec=/bin/sh "+desktopQuoted(scriptPath)+" --background\n";
 const auto bytes=(entry+"Terminal=false\nX-putgd-Managed=true\nX-putgd-StartupId="+id+"\n").toUtf8();
 if(auto error=commit(path,bytes,QFile::ReadOwner|QFile::WriteOwner,putgd::strings::resident::login_startup::entry_not_saved()))return error;
 // A failed entry replacement must leave its legacy login command usable.
 return removeScript(legacyScript);
#endif
}
}
