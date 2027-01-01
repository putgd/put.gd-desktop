// Quick redact (#1428, decision 5): one table over the matching function. A
// row is recognized words in reading order ("|" starts a new line), the
// categories asked for, and every match expected as "category: words".
#include "editor/QuickRedact.h"
#include <QCryptographicHash>
#include <QPainter>
#include <QTest>
#include <tuple>
using namespace putgd::editor;
namespace {
QList<RecognizedWord> words(const QString& page) {
 QList<RecognizedWord> out;int line=0,x=0;bool gap=false;
 for(const auto& token:QStringView(page).split(' ',Qt::SkipEmptyParts)){
  if(token==QLatin1String("|")){++line;x=0;continue;}
  if(token==QLatin1String("~~~~")){gap=true;continue;}
  // What follows a column gap ends at one right edge in every row.
  if(gap){gap=false;const auto rest=page.mid(token.begin()-page.begin()).section(QStringLiteral(" | "),0,0);x=800-int(rest.size())*8;}
  out.append({token.toString(),QRect(x,line*30,int(token.size())*8,20),90,line});x+=int(token.size())*8+8;
 }
 return out;
}
QStringList found(const QList<RecognizedWord>& candidates,const QStringList& categories) {
 QStringList out;
 for(const auto& match:quickRedact::find(candidates,categories)){QStringList text;for(const int w:match.words)text.append(candidates.at(w).text);out.append(match.category+": "+text.join(' '));}
 return out;
}
const QStringList all{"email","phone","ip","card","key"};
QStringList found(const QList<RecognizedWord>& candidates,const quickRedact::Result& result) {
 QStringList out;
 for(const auto& match:result.matches){QStringList text;for(const int w:match.words)text.append(candidates.at(w).text);out.append(match.category+": "+text.join(' '));}
 return out;
}
// #1940: hex and base64 that no scanner reads as a secret in source, made at run time from a seed.
QString hexOf(const char* seed,int length) {
 QByteArray out;for(int i=0;out.size()<length;++i)out+=QCryptographicHash::hash(QByteArray(seed)+QByteArray::number(i),QCryptographicHash::Sha256).toHex();
 return QString::fromLatin1(out.left(length));
}
QString base64Of(const char* seed,int length) {
 QByteArray out;for(int i=0;out.size()<length;++i)out+=QCryptographicHash::hash(QByteArray(seed)+QByteArray::number(i),QCryptographicHash::Sha256).toBase64(QByteArray::OmitTrailingEquals);
 return QString::fromLatin1(out.left(length));
}
quickRedact::Sources account(const QString& login,const QString& realName) {quickRedact::Sources s;s.login=login;s.realName=realName;return s;}
quickRedact::Sources terms(const QStringList& list) {quickRedact::Sources s;s.terms=list;return s;}
quickRedact::Sources patterns(const QStringList& list) {quickRedact::Sources s;s.patterns=list;return s;}
}
Q_DECLARE_METATYPE(putgd::editor::quickRedact::Sources)
class QuickRedactTest final:public QObject {
 Q_OBJECT
private slots:
 void eachMatchNamesItsRule() {
  const auto token="ghp_"+hexOf("rule2134",36);
  const auto page=words("mail jane@example.com | call +1 415 555 0100 | host 10.0.0.12 | card 4111 1111 1111 1111 | token "+token);
  QHash<QString,QString> rules;for(const auto& match:quickRedact::find(page,all))rules[match.category]=match.rule;
  QCOMPARE(rules.value("email"),QString("email"));QCOMPARE(rules.value("phone"),QString("phone"));QCOMPARE(rules.value("ip"),QString("ip.v4"));
  // #3667: a card's end and an address read as one word keep the address's own rule.
  const auto joined=quickRedact::find(words("51051051051051002001:db8::1f x"),{"ip"});
  QCOMPARE(joined.size(),1);QCOMPARE(joined.first().rule,QString("ip.v6"));
  QCOMPARE(rules.value("card"),QString("card"));QVERIFY2(rules.value("key").startsWith("key.prefix."),qPrintable(rules.value("key")));
  const auto listed=words("Project Aurora ticket JIRA-42");
  quickRedact::Sources sources;sources.terms={"Project Aurora"};sources.patterns={"\\bJIRA-\\d+\\b"};
  QStringList seen;for(const auto& match:quickRedact::find(listed,{"list"},sources,2000).matches)seen.append(match.rule);
  QCOMPARE(seen,(QStringList{"list.word","list.pattern.1"}));
  // A match is still its kind and words: the rule takes no part in comparing two.
  QCOMPARE((quickRedact::Match{"card",{1,2},"card"}),(quickRedact::Match{"card",{1,2}}));
 }
 void secondReadIsMatchedApart() {
  const auto twice=[](const QString& a,const QString& b,bool mark){
   QList<RecognizedWord> out{{a,QRect(0,0,int(a.size())*8,20),40,0}};
   out.append({b,QRect(1,1,int(b.size())*8,20),70,0,mark});
   return out;
  };
  // Ten hex digits a read: a doubled seven-digit one is too little run together to be a key (#1971).
  const QString sha=QStringLiteral("SHORT_SHA=")+QStringLiteral("2f6424a9c1");
  QCOMPARE(found(twice(sha,sha,false),all),QStringList{"key: "+sha+" "+sha});
  QCOMPARE(found(twice(sha,sha,true),all),QStringList{});
  const QString token=QStringLiteral("gh")+QStringLiteral("p_")+QStringLiteral("a1B2c3D4e5").repeated(3)+QStringLiteral("F6g7H8");
  const QString misread=QStringLiteral("gnp_")+QStringLiteral("a1B2c3D4e5").repeated(2);
  QCOMPARE(found(twice(misread,misread,true),all),QStringList{});
  const auto both=twice(misread,token,true);
  const auto matches=quickRedact::find(both,all);
  QCOMPARE(matches.size(),qsizetype(1));QCOMPARE(matches.first().words,QList<int>{1});
  QCOMPARE(matches.first().category,QStringLiteral("key"));
  // The second read is matched among the first read's other lines: a line of
  // a public key read again stays part of its PEM block, not a key.
  {const QString body=QStringLiteral("MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAu1SU1LfVLPHCozMxH2Mo");
   QList<RecognizedWord> pem{{QStringLiteral("-----BEGIN"),QRect(0,0,80,20),90,0},{QStringLiteral("PUBLIC"),QRect(88,0,48,20),90,0},{QStringLiteral("KEY-----"),QRect(144,0,64,20),90,0},
                             {body.left(40)+QStringLiteral("§"),QRect(0,30,520,20),35,1},{QStringLiteral("-----END"),QRect(0,60,64,20),90,2},{QStringLiteral("PUBLIC"),QRect(72,60,48,20),90,2},{QStringLiteral("KEY-----"),QRect(128,60,64,20),90,2}};
   QCOMPARE(found(pem,all),QStringList{});
   pem.append({body,QRect(1,31,520,20),80,0,true});
   QCOMPARE(found(pem,all),QStringList{});}
  // Both reads right about the same token: one finding, not two (Sol on #1920).
  {const auto same=twice(token,token,true);
   QCOMPARE(found(same,all),QStringList{"key: "+token});}
  // A first-read match that wraps from the end of one row to the start of the
  // next spans a box over words it does not cover; a second-read match there
  // is its own finding (Sol on #1920).
  {auto wrapped=words(QStringLiteral("aaaaaaaaaaaaaaaaaaaaaaaa 123456 | 654321"));
   wrapped.append({QStringLiteral("111111"),QRect(60,0,48,20),70,0,true});
   wrapped.append({QStringLiteral("222222"),QRect(116,0,48,20),70,0,true});
   const auto result=quickRedact::find(wrapped,{"list"},patterns({R"(\d{6}\s\d{6})"}));
   QCOMPARE(found(wrapped,result),(QStringList{"list: 123456 654321","list: 111111 222222"}));}
  // A second read longer than a clipped first read reaches past its cover: both stay.
  {QList<RecognizedWord> clipped{{QStringLiteral("JIRA-123456789012"),QRect(0,0,136,20),40,0},{QStringLiteral("JIRA-123456789012345"),QRect(0,0,160,20),70,0,true}};
   QCOMPARE(found(clipped,quickRedact::find(clipped,{"list"},patterns({R"(JIRA-\d+)"}))),(QStringList{"list: JIRA-123456789012","list: JIRA-123456789012345"}));}
  // The first read's overlapping word is no neighbour of the second read's match.
  QImage image(400,40,QImage::Format_RGB32);image.fill(Qt::white);
  const auto boxes=quickRedact::markBoxes(both,matches.first(),image.rect(),image);
  QCOMPARE(boxes.size(),qsizetype(1));QVERIFY(boxes.first().mark.contains(both.at(1).rect));
 }
 void categoriesMatchTheirShapes_data() {
  QTest::addColumn<QString>("page");QTest::addColumn<QStringList>("categories");QTest::addColumn<QStringList>("expected");
  QTest::newRow("two phones on one line")<<"2125550100 4155550100"<<QStringList{"phone"}<<QStringList{"phone: 2125550100","phone: 4155550100"};
  const auto prefix=QString("gh")+"p_"+"aB3dE5fG7hJ9kL1mN3pQ"+"5rS7tU9vW1xY3zA5",tail=QString("q7Xb9Lr2Vt");
  QTest::newRow("wrapped token with valid prefix")<<prefix+" | "+tail<<all<<QStringList{"key: "+prefix+" "+tail};
  QTest::newRow("email after unrelated numeric line")<<"ALPHA BRAVO CHARLIE | SYNTHETIC TEXT 1428 | hello@example.test"<<QStringList{"email"}<<QStringList{"email: hello@example.test"};
  QTest::newRow("email after prose line")<<"Please email | john@example.com"<<QStringList{"email"}<<QStringList{"email: john@example.com"};
  QTest::newRow("email hard wrapped at terminal column")<<"ABCDEFGHIJKLMNO | PQRSTUVWXYZABCD | Contact john.sm | ith@example.com"<<QStringList{"email"}<<QStringList{"email: john.sm ith@example.com"};
  QTest::newRow("email")<<"Write to jane.doe+invoices@example.co.uk today"<<all<<QStringList{"email: jane.doe+invoices@example.co.uk"};
  QTest::newRow("email wrapped across lines")<<"Contact jane.doe@ | example.com for access"<<all<<QStringList{"email: jane.doe@ example.com"};
  QTest::newRow("international phone across words")<<"Call +44 20 7946 0958 now"<<all<<QStringList{"phone: +44 20 7946 0958"};
  QTest::newRow("national phone with parentheses")<<"Office (555) 123-4567 ext"<<all<<QStringList{"phone: (555) 123-4567"};
  QTest::newRow("phone with O and l confused")<<"Mobile 555 O12 34l7"<<all<<QStringList{"phone: 555 O12 34l7"};
  QTest::newRow("IPv4 with S and l confused")<<"Server 192.168.l.S0 answered"<<all<<QStringList{"ip: 192.168.l.S0"};
  QTest::newRow("IPv4 with a port")<<"Listening on 10.0.0.2:8443"<<all<<QStringList{"ip: 10.0.0.2:8443"};
  QTest::newRow("IPv6 compressed")<<"Route via 2001:db8::8a2e:370 here"<<all<<QStringList{"ip: 2001:db8::8a2e:370"};
  QTest::newRow("IPv6 with O confused")<<"Peer fe80::1ff:fe23:4567:89Oa up"<<all<<QStringList{"ip: fe80::1ff:fe23:4567:89Oa"};
  QTest::newRow("code scope and time are not IPv6")<<"std::vector at 12:30:45 a::b"<<all<<QStringList{};
  QTest::newRow("card in groups, Luhn valid")<<"Card 4111 1111 1111 1111 expires"<<all<<QStringList{"card: 4111 1111 1111 1111"};
  // #1820 acceptance: shapes found on real screens.
  QTest::newRow("AWS key after an equals sign")<<"export AWS_ACCESS_KEY_ID=AKIAIOSFODNN7EXAMPLE"<<all<<QStringList{"key: AWS_ACCESS_KEY_ID=AKIAIOSFODNN7EXAMPLE"};
  QTest::newRow("a number before a card passes the card check with it")<<"1111 4111 1111 1111 1111 x | 1111 4111 1111 1111 1111203.0.113.250 x"<<QStringList{"card"}
   <<QStringList{"card: 1111 4111 1111 1111 1111","card: 1111 4111 1111 1111 1111203.0.113.250"};
  QTest::newRow("cards that end the rows of a table")<<"18 Sam +82 10-8045-8908 5294 2317 5284 0376 | 19 Ann +82 10-8045-8909 5219 7028 4410 6663 | 20 Bob +82 10-8045-8910 4444 6185 9101 3565"<<QStringList{"card"}
   <<QStringList{"card: 5294 2317 5284 0376","card: 5219 7028 4410 6663","card: 4444 6185 9101 3565"};
  QTest::newRow("Luhn invalid is no card")<<"Ref 4111 1111 1111 1112 x"<<QStringList{"card"}<<QStringList{};
  const auto aws=QString("AK")+"IA"+"IOSFODNN7"+"EXAMPLE";
  const auto github=QString("gh")+"p_"+"aB3dE5fG7hJ9kL1mN3pQ"+"5rS7tU9vW1xY3zA5";
  const auto gitlab=QString("gl")+"pat-"+"xY7zA9bC1d"+"E3fG5hJ7kL";
  const auto slack=QString("xo")+"xb-"+"1234567890-"+"abcdefghij";
  const auto stripe=QString("sk")+"_li"+"ve_"+"4eC39HqLyjWD"+"arjtT1zdp7dc";
  const auto jwt=QString("ey")+"JhbGciOiJIUzI1NiJ9."+"ey"+"JzdWIiOiIxIn0."+"c2lnbmF0dXJlMTIz";
  const auto begin=QString("-----BEGIN ")+"PRIV"+"ATE KEY-----",end=QString("-----END ")+"PRIV"+"ATE KEY-----",body=QString("MIIEvQIBADAN")+"BgkqhkiG9w0BAQEFAASC";
  QTest::newRow("AWS access key ID")<<"id = "+aws<<all<<QStringList{"key: "+aws};
  QTest::newRow("GitHub token")<<"value "+github<<all<<QStringList{"key: "+github};
  QTest::newRow("GitLab token")<<"use "+gitlab<<all<<QStringList{"key: "+gitlab};
  {const auto split=QString("g")+" Lpat-"+"sFemwPgF-3ZHngBqpURT";
   QTest::newRow("GitLab token read with its l as L, split after g")<<"4 GITLAB_TOKEN="+split<<all<<QStringList{"key: 4 GITLAB_TOKEN="+split};}
  // As recognition really returns them (#1428, the candidate pages measured on
  // fe838a950 and the realistic-token pages): long runs split into pieces with
  // misread characters, a separator lost or doubled, dashes read as other signs.
  const auto jwtPieces=QString("ey) hbGciOiJub25lin0. ")+"ey"+"jzdWliOijzeWS50aGVOaWwMtaW52YWxpZCJ}9. bm9OLWEtc2InbmF OdXj!";
  QTest::newRow("JWT split, its head and a brace misread")<<"Bearer "+jwtPieces<<all<<QStringList{"key: "+jwtPieces};
  const auto hexPieces=QString("024c56c5a7981f8")+" b29f289263d07 104 "+"457e2flccc84t490342a07aa"+" 75204e936";
  QTest::newRow("hex digest split, l and t misread")<<hexPieces<<all<<QStringList{"key: "+hexPieces};
  QTest::newRow("base64 split into five pieces")<<"c3ludGhid GijlG xvbmeg cnVulHNoY XBIIGZpeHR1cmU="<<all<<QStringList{"key: c3ludGhid GijlG xvbmeg cnVulHNoY XBIIGZpeHR1cmU="};
  const auto pemBegin=QString("--~-BEGIN ")+"PRIV"+"ATE KEY----",pemEnd=QString("-—--END ")+"PRIV"+"ATE KEY----";
  QTest::newRow("PEM block, dashes misread, body damaged")<<pemBegin+" | c3ludG hid GijlGludmFsaWwQga2V51G1hd | "+pemEnd<<all<<QStringList{"key: "+pemBegin+" c3ludG hid GijlGludmFsaWwQga2V51G1hd "+pemEnd};
  QTest::newRow("Slack token")<<"chat "+slack+" here"<<all<<QStringList{"key: "+slack+" here"};
  QTest::newRow("Stripe key")<<stripe+" set"<<all<<QStringList{"key: "+stripe+" set"};
  QTest::newRow("JWT")<<"Bearer "+jwt<<all<<QStringList{"key: "+jwt};
  QTest::newRow("PEM private key block")<<begin+" | "+body+" | Zm9vYmFy "+end+" done"<<all<<QStringList{"key: "+begin+" "+body+" Zm9vYmFy "+end+" done"};
  {const auto pg=QString("postgres://app_user:")+"o6!y*G3Sgq"+"jRr8#AzU@10.32.190.22:5432/prod";
   QTest::newRow("a connection string with a password")<<"url "+pg<<all<<QStringList{"key: "+pg};
   QTest::newRow("a connection string split by recognition")<<"postgres://app_user :06! y*G3Sgq"+QString("jRr8#AzU@10.32.190.22:5432/prod")<<all<<QStringList{"key: postgres://app_user :06! y*G3Sgq"+QString("jRr8#AzU@10.32.190.22:5432/prod")};
  }
  {const auto slack=QString("https://hooks.slack.com/services/")+"TZSAMVP0C/BG3X3JY75/"+"B5bIUbqVUVxFD1Os2MNmZXOA";
   const auto misread=QString("https://hooks.slLack.com/services/")+"TZSAMVPOC/BG3X3JY75/"+"B5bIUDQVUVXFD10s2MNMZXOA";
   const auto discord=QString("https://discord.com/api/webhooks/")+"1187362049118123456/"+"Zq8Lm2Vx7Tz4Rb8Nc1Kp6Wd3Hs5Jg0Fy";
   QTest::newRow("a Slack webhook")<<"hook "+slack<<all<<QStringList{"key: "+slack};
   QTest::newRow("a Slack webhook as recognition misreads it")<<misread<<all<<QStringList{"key: "+misread};
   QTest::newRow("a Discord webhook")<<"# Discord: "+discord<<all<<QStringList{"key: "+discord};
   QTest::newRow("a Slack page that is no webhook stays visible")<<"https://api.slack.com/apps https://hooks.slack.com/"<<all<<QStringList{};}
  {const auto openai=QString("sk-")+"proj-"+"Vq7Zr2Lp9XkT4mWbT3Bl"+"bkFJn8Yc5Rd1Hs6Qe3Ug";
   const auto anthropic=QString("sk-")+"ant-api03-"+"cw6rFL9ges3oH4nsYPqw"+"uf75KZuFk6ZvBsNH-ggw";
   const auto google=QString("AI")+"za"+"2XIThrWWmz_SKMCC_ZsP"+"r3kk-HGDl9_ykQY";
   const auto npm=QString("np")+"m_"+"GbdijE3mhEah5i8WSEqty"+"Q7boviOYApBTro7";
   const auto hf=QString("h")+"f_"+"FBWMJXMsTboQsSZOBrA"+"xzNjqLmWpKrTs";
   const auto sendgrid=QString("S")+"G."+"vtP4VGTvg-q_NZDzD8ANfn."+"CJiRpIZuptzIZxIryKyh9ZOkDtq57uMVk4Jp8d3HZGn";
   const auto ocean=QString("do")+"p_v1_"+"d88268ac6371c4bc2e05f571e4c11a98"+"c13bea97aee322da81676ac7047c5f0d";
   const auto shopify=QString("sh")+"pat_"+"e33b58c5264392f6"+"d0492555b8ad9c1e";
   const auto twilio=QString("S")+"K"+"b692cc1a230bd2f8"+"57b7d5b2d55685a1";
   const auto mailgun=QString("ke")+"y-"+"7896b99d719f5a08"+"c8b0d388fced1bb0";
   QTest::newRow("an OpenAI key")<<"OPENAI_API_KEY="+openai<<all<<QStringList{"key: OPENAI_API_KEY="+openai};
   QTest::newRow("an Anthropic key")<<"key "+anthropic<<all<<QStringList{"key: "+anthropic};
   QTest::newRow("a Google API key")<<"key "+google<<all<<QStringList{"key: "+google};
   QTest::newRow("an npm token")<<"token "+npm<<all<<QStringList{"key: "+npm};
   QTest::newRow("a Hugging Face token")<<"token "+hf<<all<<QStringList{"key: "+hf};
   QTest::newRow("a SendGrid key split after SG.")<<"SENDGRID_KEY=S"+QString("G. ")+sendgrid.mid(3)<<all<<QStringList{"key: SENDGRID_KEY=S"+QString("G. ")+sendgrid.mid(3)};
   QTest::newRow("a DigitalOcean token after its name")<<"DO_TOKEN="+ocean<<all<<QStringList{"key: DO_TOKEN="+ocean};
   QTest::newRow("a Shopify token")<<"token "+shopify<<all<<QStringList{"key: "+shopify};
   QTest::newRow("a Twilio key")<<"sid "+twilio<<all<<QStringList{"key: "+twilio};
   QTest::newRow("a Mailgun key")<<"mail "+mailgun<<all<<QStringList{"key: "+mailgun};
   QTest::newRow("words that start like a prefix stay visible")<<"TASK SKU-1234 key-value hfold npmrc AIzone SG.config"<<all<<QStringList{};}
  {const auto azure=QString("https://prod-12.westus.logic.azure.com/workflows/abc/triggers/manual/paths/invoke?api-version=2016-06-01&a=1&b=2&c=3&sp=%2Ftriggers&sv=1.0&sig=")+"q9Lm2Vx7Tz4Rb8Nc1Kp6Wd3Hs5";
   QTest::newRow("an Azure webhook with many parameters")<<azure<<QStringList{"key"}<<QStringList{"key: "+azure};}
  {const auto chat=QString("https://chat.googleapis.com/v1/spaces/AAA/messages?key=")+"AIzaSyDdI0hCZtE6vySjMm"+"&token="+QString(16,'X');
   QTest::newRow("a Google Chat webhook with one real credential")<<chat<<QStringList{"key"}<<QStringList{"key: "+chat};}
  QTest::newRow("a secret-named value in a word")<<"DB_PASSWORD="+QString("Tr0ub4dor")+"&3xyz!Q"<<all<<QStringList{"key: DB_PASSWORD="+QString("Tr0ub4dor")+"&3xyz!Q"};
  QTest::newRow("a secret-named value after its name")<<"password: "+QString("Hn4!vQ8z")+"R2#wLp"<<all<<QStringList{"key: "+QString("Hn4!vQ8z")+"R2#wLp"};
  QTest::newRow("a quoted value in JSON")<<"\"client_secret\": \""+QString("q9Lm2Vx7")+"Tz4Rb8Nc\","<<all<<QStringList{"key: \""+QString("q9Lm2Vx7")+"Tz4Rb8Nc\","};
  QTest::newRow("a name and value around a lone equals sign")<<"API_KEY = "+QString("q9Lm2Vx7")+"Tz4Rb8Nc"<<all<<QStringList{"key: "+QString("q9Lm2Vx7")+"Tz4Rb8Nc"};
  QTest::newRow("basic credentials after Authorization")<<"Authorization: Basic "+QString("dXNlcjpw")+"YXNz"<<all<<QStringList{"key: "+QString("dXNlcjpw")+"YXNz"};
  {const auto publishable=QString("pk")+"_live_"+"51VEWWvHWLlOupEdQRNvTZ07KS22Md1OXbXWv5bVFQII5SBGHsW3TbeJfMB5bHr2b";
   const auto assignment="STRIPE_PUBLISHABLE_KEY="+publishable;
   const auto webhook=QString("wh")+"sec_"+"b5MoP7zF3sHt9aRmK4jNvX8g6cWqT2Lk";
   QTest::newRow("a webhook secret before a publishable key still gets covered")<<webhook+" "+assignment<<QStringList{"key"}<<QStringList{"key: "+webhook};}
  {const auto grafana=QString("bt")+"Zq8Lm2Vx7Tz4Rb8Nc1Kp6Wd3Hs5Jg0Fy";
   QTest::newRow("a Grafana token split after glc")<<"token gl"+QString("c ")+grafana<<QStringList{"key"}<<QStringList{"key: gl"+QString("c ")+grafana};}
  {const auto bot=QString("123456:")+"ABC-DEF1234ghIkl-zyx57W2v1u123ew11";
   QTest::newRow("a Telegram bot token")<<"bot "+bot<<QStringList{"key"}<<QStringList{"key: "+bot};}
  {const auto dsn=QString("https://8f2c41d0")+"7b9e4a63@o41872.ingest.sentry.io/552";
   QTest::newRow("a Sentry DSN")<<"dsn "+dsn<<QStringList{"key"}<<QStringList{"key: "+dsn};}
  {const auto pw=QString("Crane")+"7"+"Queue";const QStringList key{"key"};
   const auto user=QString("alice")+":"+pw,fetch=QString("cu")+"rl";
   QTest::newRow("curl's user and password")<<"$ "+fetch+" -u "+user+" https://api.example.com/v1/me"<<key<<QStringList{"key: "+user};
   QTest::newRow("redis-cli -a")<<"$ redis-cli -h cache -a "+pw+" ping"<<key<<QStringList{"key: "+pw};
   QTest::newRow("a registry login's -p")<<"$ docker login -u alice -p "+pw+" registry.example.com"<<key<<QStringList{"key: "+pw};
   QTest::newRow("sshpass -p")<<"$ sshpass -p "+pw+" ssh deploy@nas"<<key<<QStringList{"key: "+pw};
   QTest::newRow("a Java system property")<<"$ java -Dspring.datasource.password="+pw+" -jar app.jar"<<key<<QStringList{"key: -Dspring.datasource.password="+pw};
   const auto discord=QString("MTEyMzQ1Njc4OTAxMjM0NTY3")+".GhIjKl."+"aBcDeFgHiJkLmNoPqRsTuVwXyZ0123456789ab";
   QTest::newRow("a Discord bot token")<<"client.run('"+discord+"')"<<key<<QStringList{"key: client.run('"+discord+"')"};
   const auto age=QString("AGE-SECRET")+"-KEY-1"+"QPZRY9X8GF2TVDW0S3JN54KHCE6MUA7LQPZRY9X8GF2TVDW0S3JN54KHCE6MUA7LQPZRY9";
   QTest::newRow("an age secret key")<<age<<key<<QStringList{"key: "+age};
   const auto tailscale=QString("tskey")+"-auth-"+"kAbc123Def456GhiJ-AbcDef123456GhiJkl789MnoPqr012StuVwx";
   QTest::newRow("a Tailscale key")<<"$ tailscale up --authkey "+tailscale<<key<<QStringList{"key: "+tailscale};
   const auto bootstrap=QString("abcdef")+"."+"0123456789abcdef";
   QTest::newRow("a kubeadm token")<<"kubeadm token create printed "+bootstrap<<key<<QStringList{"key: "+bootstrap};
   const auto totp=QString("JBSW Y3DP")+" EHPK 3PXP";
   QTest::newRow("a TOTP setup key under its label")<<"Can't scan it? Enter this key: | "+totp+" "+totp<<key<<QStringList{"key: "+totp+" "+totp};
   QTest::newRow("smbclient's password quoted after the user")<<"$ smbclient //nas/share -U alice%'orchard"+QString(" lantern'")<<key<<QStringList{"key: alice%'orchard lantern'"};
   QTest::newRow("a MySQL password glued to -p")<<"$ mysql -u root -p"+pw+" -h db"<<key<<QStringList{"key: -p"+pw};
   QTest::newRow("a password flag with an equals sign")<<"$ mysqldump --user=app --password="+pw+" shop"<<key<<QStringList{"key: --password="+pw};
   QTest::newRow("a token flag and its value")<<"$ deploy --token "+pw+" --region eu"<<key<<QStringList{"key: "+pw};
   QTest::newRow("a passphrase of words")<<"wpa_passphrase=correct horse battery staple"<<key<<QStringList{"key: wpa_passphrase=correct horse battery staple"};
   const auto session=QString("k3j4h5g6f7d8s9a0")+"q1w2e3r4t5y6u7i8";
   QTest::newRow("a session cookie")<<"Cookie: sessionid="+session+";"<<key<<QStringList{"key: sessionid="+session+";"};
   QStringList seed,expected;const QStringList phrase{"abandon","ability","able","about","above","absent","absorb","abstract","absurd","abuse","access","accident"};
   for(int i=0;i<phrase.size();++i){seed<<QString::number(i+1)+". "+phrase.at(i);expected<<"key: "+QString::number(i+1)+". "+phrase.at(i);if(i%3==2&&i+1<phrase.size())seed<<"|";}
   QTest::newRow("a numbered seed phrase")<<"Your recovery phrase | "+seed.join(' ')<<key<<expected;
   QTest::newRow("a short numbered list stays visible")<<"1. apples 2. bread 3. milk"<<key<<QStringList{};
   const auto h32=hexOf("e",32),b44=base64Of("w",43)+"=";
   // Fails closed: a public ID beside a word that looks like a secret of its own stays covered with it.
   QTest::newRow("a token after an ID stays covered")<<"Event ID: "+h32+" "+QString("gh")+"p_"+base64Of("g",36).replace('+','a').replace('/','b')<<key<<QStringList{"key: Event ID: "+h32+" gh"+QString("p_")+base64Of("g",36).replace('+','a').replace('/','b')};
   QTest::newRow("a WireGuard public key stays visible")<<"PublicKey = "+b44<<key<<QStringList{};
   QTest::newRow("a WireGuard private key stays covered")<<"PrivateKey = "+b44<<key<<QStringList{"key: PrivateKey = "+b44};
  }
 }
 void categoriesMatchTheirShapes() {
  QFETCH(QString,page);QFETCH(QStringList,categories);QFETCH(QStringList,expected);
  QCOMPARE(found(words(page),categories),expected);
 }
 void aLabelInAPhonesWordKeepsItsColumns() {
  const QList<RecognizedWord> row{{"123",QRect(0,10,24,14),90,0},{"456",QRect(32,10,24,14),90,0},{"Contact020",QRect(106,10,80,14),90,0},{"7946",QRect(194,10,32,14),90,0},{"0958",QRect(234,10,32,14),90,0},
   {"Ref020",QRect(0,40,48,16),90,1},{"7946",QRect(56,44,32,12),90,1},{"0958",QRect(96,44,32,12),90,1}};
  QCOMPARE(found(row,all),(QStringList{"phone: Contact020 7946 0958","phone: Ref020 7946 0958"}));
 }
 void cardsInsideHexWords() {
  const auto glued=QStringLiteral("4111111111111111")+hexOf("z",30);
  QList<RecognizedWord> card{{glued,QRect(0,0,int(glued.size())*8,14),90,0}};
  QCOMPARE(found(card,QStringList{"card"}),QStringList{"card: "+glued});
  const auto sized=QStringLiteral("4111111111111111")+hexOf("z",16);
  QList<RecognizedWord> listed{{sized,QRect(0,0,int(sized.size())*8,14),90,0},{"refs/tags/v1.4.2",QRect(int(sized.size())*8+16,0,128,14),90,0}};
  QCOMPARE(found(listed,QStringList{"card"}),QStringList{"card: "+sized});
 }
 void misreadKeyIdInPieces() {
  const auto read=[](const QStringList& words,int gap){QList<RecognizedWord> row;int x=12;for(const auto& word:words){const int width=int(word.size())*8;row.append({word,QRect(x,20,width,19),40,0});x+=width+gap;}return found(row,{"key"});};
  const QStringList two{QString("AK")+"TAQ7XWM2K","D9RTP4VBN"},four{QString("AK")+"T","AYOHJ","S5T","64BKIUAMX"};
  for(const auto& pieces:{two,four})QCOMPARE(read(pieces,3),QStringList{"key: "+pieces.join(' ')});
  // A space apart they are words, and so are pieces that make no key ID's length or are all words and numbers.
  QCOMPARE(read(two,12),QStringList{});
  QCOMPARE(read({two.first(),"D9RTP4V"},3),QStringList{});
  QCOMPARE(read({QString("AK")+"TA","14B","2026","PLANERING"},3),QStringList{});
  QCOMPARE(read({QString("AK")+"TASX","OCHREGLR","VIDKOP"},3),QStringList{});
  QCOMPARE(read({QString("AK")+"TASXBRQP","KTVNWPMSLX"},3),QStringList{});
  QCOMPARE(read({QString("AK")+QStringLiteral("TA\u015e"),"2026","PLANERINGEN"},3),QStringList{});
  // Neon on #3467: punctuation around it, one last character on its own, the longer misreadings, and a public label before it.
  const QStringList quoted{"\""+two.first(),two.last()+"\","},tail{QString("AK")+"TAQZXWMNKDRTPYVBC","7"},longer{QString("AK")+"TIAQ7XWM2K","D9RTP4VBN"},swapped{QString("AK")+"ITAQ7XWM2K","D9RTP4VBN"};
  for(const auto& pieces:{quoted,tail,longer,swapped})QCOMPARE(read(pieces,3),QStringList{"key: "+pieces.join(' ')});
  const QList<RecognizedWord> labelled{{"PublicKey:",QRect(12,20,80,19),90,0},{two.first(),QRect(100,20,88,19),40,0},{two.last(),QRect(191,20,72,19),40,0}};
  QCOMPARE(found(labelled,{"key"}),QStringList{"key: PublicKey: "+two.join(' ')});
 }
 void aPublicValueRunsOnOnlyOverWrappedRows() {
  const auto signature="b="+base64Of("c",60),tail=base64Of("t",20),key=base64Of("p",60);
  QList<RecognizedWord> rows{{"DKIM-Signature:",QRect(0,0,120,20),90,0},{"v=1;",QRect(128,0,32,20),90,0},{signature,QRect(0,30,496,20),90,1},
                             {tail,QRect(0,60,160,20),90,2},{key,QRect(0,90,480,20),90,3}};
  QCOMPARE(found(rows,QStringList{"key"}),QStringList{"key: "+key});
 }
 void gitLabTokenWithoutADigit() {
  const auto read=[](int confidence){return found({{"gp",QRect(0,20,16,13),90,0},{"at-QwmesU",QRect(18,20,57,13),confidence,0},{"vyKtj",QRect(77,20,27,13),confidence,0},{"MSPmfMbvWr",QRect(106,20,77,13),confidence,0}},{"key"});};
  QCOMPARE(read(40),QStringList{"key: gp at-QwmesU vyKtj MSPmfMbvWr"});
  QCOMPARE(read(0),QStringList{"key: gp at-QwmesU vyKtj MSPmfMbvWr"});
  QCOMPARE(read(95),QStringList{});
 }
 void recoveryCodesAfterASentenceWithANumber() {
  for(const auto* text:{"Keep these 10 codes | in a safe place.","Use a 2FA code | if you lose your phone.","You have 8 unused | recovery codes left."})
   QCOMPARE(found(words(QString("Recovery codes | ")+text+" | e2qz-swey 7r2p-b93p | 65kq-hsww 5k4g-6pfz"),QStringList{"key"}).mid(1),(QStringList{"key: e2qz-swey 7r2p-b93p","key: 65kq-hsww 5k4g-6pfz"}));
 }
 void adjacentControlsKeepStackedPasswords() {
  const auto placed=[](const QString& text,int x,int line){QList<RecognizedWord> out;for(const auto& word:text.split(' ')){out.append({word,QRect(x,line*40,int(word.size())*8,20),90,line});x+=int(word.size()+1)*8;}return out;};
  const QString password=QString("hK7m")+"Q2xR9v";
  for(const auto& categories:{QStringList{"key"},all}){
   for(const auto& label:QStringList{"Password:","Password","Wi-Fi password"}){
    for(const auto& side:QStringList{"Copy","Reveal","Edit","Overview","Device name","Regenerate","Network details","Device 42","User: alice99","Host: db01","Token: Crane7Queue!","TOKEN=Crane7Queue!","Token:Crane7Queue!",QString::fromUtf8("密码：Summer2024!"),QString::fromUtf8("• Token: Crane7Queue!"),"1. API key: Crane7Queue!","Crane7Queue!"}){
     auto row=placed(label,24,0)+placed(side,400,0);const int secret=int(row.size());row+=placed(password,24,1);
     const auto matches=quickRedact::find(row,categories);
     QVERIFY2(std::any_of(matches.cbegin(),matches.cend(),[&](const auto& match){return match.words.contains(secret);}),qPrintable(label+" / "+side));
    }
   }
   for(const auto& side:QStringList{"Copy","Device name","Network details","Device 42","5 GHz","2.4 GHz","WPA2","Channel 6","Step 2","Crane7Queue!"}){
    for(const auto& value:QStringList{"garden lantern stone 42","correct horse battery staple"}){
    auto row=placed("Wi-Fi password",24,0)+placed(side,400,0);const int secret=int(row.size());row+=placed(value,24,1);
    const auto matches=quickRedact::find(row,categories);
    for(int w=secret;w<row.size();++w)QVERIFY2(std::any_of(matches.cbegin(),matches.cend(),[&](const auto& match){return match.words.contains(w);}),qPrintable(side));
    }
   }
   for(const auto& label:QStringList{"Password","Password:","Passcode"})for(const auto& value:QStringList{"84729103","tuna salad 77","482913"}){
    // Only Passcode takes a six-digit value as a stacked field.
    if(value.size()==6&&label!="Passcode")continue;
    auto row=placed(label,24,0)+placed("Crane7Queue!",400,0);const int secret=int(row.size());row+=placed(value,24,1);
    const auto matches=quickRedact::find(row,categories);
    for(int w=secret;w<row.size();++w)QVERIFY2(std::any_of(matches.cbegin(),matches.cend(),[&](const auto& match){return match.words.contains(w);}),qPrintable(label+" / "+value));
   }
   // A digitless password split by OCR is still secret-shaped when read together.
   const auto split=placed("Wi-Fi password",24,0)+placed("Crane7Queue!",400,0)
    +placed("WDchbB? sndFWdLe",24,1)+placed("Office",400,1);
   const auto splitMatches=quickRedact::find(split,categories);
   for(int w=3;w<5;++w)QVERIFY(std::any_of(splitMatches.cbegin(),splitMatches.cend(),[&](const auto& match){return match.words.contains(w);}));
   const auto rtl=placed("Overview",160,0)+placed(QString::fromUtf8("סיסמה:"),300,0)+placed(password,300,1);
   const auto matches=quickRedact::find(rtl,categories);
   QVERIFY(std::any_of(matches.cbegin(),matches.cend(),[](const auto& match){return match.words.contains(2);}));
  }
 }
 void connectionStringPasswordSplitAtItsAt() {
  const QString first="postgres://app:p@",second=QString("ss!w0")+"rd@db.internal:5432/app";
  QList<RecognizedWord> page;
  page.append({first,QRect(10,10,int(first.size())*8,20),90,0});
  page.append({second,QRect(10+int(first.size())*8+1,10,int(second.size())*8,20),90,0});
  QCOMPARE(found(page,QStringList{"key"}),QStringList{"key: "+first+" "+second});
  // ...digits first, then the rest glued: still a password, not a port (CodeRabbit on #1967).
  const QString digits="postgres://app:1234",rest=QString("q@x")+"y@db/app";
  QList<RecognizedWord> glued;
  glued.append({digits,QRect(10,10,int(digits.size())*8,20),90,0});
  glued.append({rest,QRect(10+int(digits.size())*8+1,10,int(rest.size())*8,20),90,0});
  QCOMPARE(found(glued,QStringList{"key"}),QStringList{"key: "+digits+" "+rest});
  // ...but an @ that starts a word after a space is another word: an address beside a URL is no password.
  const QString url="https://app:example",mail="@alice@example.com";
  QList<RecognizedWord> spaced;
  spaced.append({url,QRect(10,10,int(url.size())*8,20),90,0});
  spaced.append({mail,QRect(10+int(url.size())*8+8,10,int(mail.size())*8,20),90,0});
  QCOMPARE(found(spaced,QStringList{"key"}),QStringList{});
  // ...and a port before a word space keeps the next word's addresses out of it (Sol on #1967).
  const QString host="http://localhost:3000",list="a@b.co,c@d.co";
  QList<RecognizedWord> port;
  port.append({host,QRect(10,10,int(host.size())*8,20),90,0});
  port.append({list,QRect(10+int(host.size())*8+8,10,int(list.size())*8,20),90,0});
  QCOMPARE(found(port,QStringList{"key"}),QStringList{});
 }
 void seedPhraseBesideAnotherList() {
  const QStringList seed{"abandon","ability","able","about","above","absent","absorb","abstract","absurd","abuse","access","accident"};
  const QStringList shopping{"apples","bread","milk","eggs","butter","cheese","rice","beans","onions","garlic","lemons","coffee"};
  QList<RecognizedWord> page;
  const auto put=[&](const QString& text,int x,int line){page.append({text,QRect(x,line*40,int(text.size())*8,20),90,line});};
  for(int i=0;i<12;++i){put(QString::number(i+1)+".",20,i);put(shopping.at(i),44,i);}
  put("Secret",900,2);put("Recovery",956,2);put("Phrase",1028,2);
  for(int i=0;i<12;++i){const int row=3+i/3,col=i%3;put(QString::number(i+1)+".",900+col*200,row);put(seed.at(i),924+col*200,row);}
  QStringList expected;for(int i=0;i<12;++i)expected<<"key: "+QString::number(i+1)+". "+seed.at(i);
  QCOMPARE(found(page,QStringList{"key"}),expected);
  // ...and with the other window on the right, nothing beside the label, and a "0." of its own.
  QList<RecognizedWord> right;
  const auto at=[&](const QString& text,int x,int line){right.append({text,QRect(x,line*40,int(text.size())*8,20),90,line});};
  at("Secret",24,0);at("Recovery",80,0);at("Phrase",152,0);
  for(int i=0;i<12;++i){const int row=1+i/3,col=i%3;at(QString::number(i+1)+".",24+col*200,row);at(seed.at(i),48+col*200,row);}
  at("0.",900,2);at("note",924,2);for(int i=0;i<5;++i){at(QString::number(i+1)+".",900,3+i);at(shopping.at(i),924,3+i);}
  QCOMPARE(found(right,QStringList{"key"}),expected);
  // ...and that window's list going on past 24 (CodeRabbit on #1952).
  at("25.",900,8);at("note",924,8);
  QCOMPARE(found(right,QStringList{"key"}),expected);
  // The m74 and k72 page: the phrase one word a row under its label, a shopping list beside it under its own
  // heading, whose "10." to "12." start left of the single-digit numbers.
  QList<RecognizedWord> page2;
  const auto put2=[&](const QString& text,int x,int line,int width=-1){page2.append({text,QRect(x,line*26,width<0?int(text.size())*9:width,20),90,line});};
  put2("Secret",30,0);put2("Recovery",118,0);put2("Phrase",239,0);put2("Shopping",416,0);put2("list",542,0);
  for(int i=0;i<12;++i){put2(QString::number(i+1)+".",i<9?36:28,1+i);put2(seed.at(i),60,1+i);put2(QString::number(i+1)+".",i<9?424:411,1+i);put2(shopping.at(i),452,1+i);}
  QCOMPARE(found(page2,QStringList{"key"}),expected);
  // ...and a phrase column just left of the next window's heading stays the phrase's: only a two-digit number
  // beside that window's own one-digit numbers is the other list's (Sol on #1952).
  QList<RecognizedWord> page3;
  const auto put3=[&](const QString& text,int x,int line){page3.append({text,QRect(x,line*26,int(text.size())*9,20),90,line});};
  put3("Secret",30,0);put3("Recovery",92,0);put3("Phrase",173,0);put3("Notes",416,0);
  for(int i=0;i<12;++i){const int row=1+i/3,col=i%3;put3(QString::number(i+1)+".",30+col*185,row);put3(seed.at(i),54+col*185,row);}
  QCOMPARE(found(page3,QStringList{"key"}),expected);
 }
 void codesHoldingSecrets() {
  const auto seed=QString("JBSWY3DP")+"EHPK3PXP";
  QCOMPARE(quickRedact::codeSecret("otpauth://totp/Example:alice@example.com?secret="+seed+"&issuer=Example"),QString("otp"));
  QCOMPARE(quickRedact::codeSecret("otpauth-migration://offline?data="+seed),QString("otp"));
  QCOMPARE(quickRedact::codeSecret("WIFI:T:WPA;S:HomeNet;P:"+QString("orchard")+"\\;lantern;;"),QString("wifi"));
  // A later empty P or T:nopass does not clear a password a reader takes (Sol on #1952).
  QCOMPARE(quickRedact::codeSecret("WIFI:T:WPA;P:"+QString("orchard")+"-lantern;S:HomeNet;P:;T:nopass;;"),QString("wifi"));
  // An escaped semicolon in the network's name makes no password field of its own.
  QVERIFY(quickRedact::codeSecret("WIFI:T:WPA;S:Cafe\\;P:decoy;;")!=QString("wifi"));
  // The whole content is read, however many lines it has.
  QCOMPARE(quickRedact::codeSecret("header"+QString(401,'\n')+"PASSWORD="+QString("Crane")+"7Queue"),QString("key"));
  QCOMPARE(quickRedact::codeSecret("WIFI:T:nopass;S:Cafe;P:;;"),QString());
  QCOMPARE(quickRedact::codeSecret("WIFI:S:Cafe;T:nopass;;"),QString());
  QCOMPARE(quickRedact::codeSecret("GITHUB_TOKEN="+QString("gh")+"p_"+"aB3dE5fG7hJ9kL1mN3pQ5rS7tU9vW1xY3zA5"),QString("key"));
  QCOMPARE(quickRedact::codeSecret("https://example.com/menu"),QString());
  QCOMPARE(quickRedact::codeSecret("Table 12, ask for the wine list"),QString());
 }
 void codesMatchSelectedCategories() {
  const QStringList everything=quickRedact::categories();
  const auto match=[](const QString& content,const QStringList& cats,const quickRedact::Sources& src={}){
   const auto res=quickRedact::matchCodes({content},cats,src);
   return res.codeMatches.isEmpty()?quickRedact::CodeMatch{}:res.codeMatches.first();
  };
  // vCard with phone and email.
  const QString vcard=QStringLiteral("BEGIN:VCARD\nVERSION:3.0\nFN:Maren Lindqvist\nN:Lindqvist;Maren;;;\nTEL;TYPE=CELL:+14155550192\nEMAIL;TYPE=INTERNET:maren.lindqvist@northwind.example\nUID:urn:uuid:12345678-1234-1234-1234-123456789012\nREV:20260415T120000Z\nEND:VCARD");
  QCOMPARE(match(vcard,{"email"}),(quickRedact::CodeMatch{0,"email","email"}));
  QCOMPARE(match(vcard,{"phone"}),(quickRedact::CodeMatch{0,"phone","phone"}));
  QCOMPARE(match(vcard,{"email","phone"}),(quickRedact::CodeMatch{0,"email","email"}));
  QCOMPARE(match(vcard,{"ip","card","key"}),quickRedact::CodeMatch{});
  QCOMPARE(match(vcard,{"name"},quickRedact::Sources{"mlindqvist","Maren Lindqvist",{},{}}),(quickRedact::CodeMatch{0,"name","name"}));
  QCOMPARE(match(vcard,{"list"},quickRedact::Sources{{},{},{"northwind"},{}}),(quickRedact::CodeMatch{0,"list","list"}));
  QCOMPARE(match(vcard,{"list"},quickRedact::Sources{{},{},{},{R"(Maren\s+Lindqvist)"}}),(quickRedact::CodeMatch{0,"list","list"}));
  // vCard with folded lines and URI-typed TEL.
  const QString foldedVcard=QStringLiteral("BEGIN:VCARD\r\nVERSION:4.0\r\nitem1.EMAIL:\r\n maren.lindqvist@northwind.example\r\nTEL;VALUE=URI:tel:+1-415-555-0192;ext=42\r\nEND:VCARD");
  QCOMPARE(match(foldedVcard,{"email"}),(quickRedact::CodeMatch{0,"email","email"}));
  QCOMPARE(match(foldedVcard,{"phone"}),(quickRedact::CodeMatch{0,"phone","phone"}));
  // vCard with only a name and URL (numeric path ID, no TEL/EMAIL) stays uncovered by email/phone/card/ip/key.
  const QString plainVcard=QStringLiteral("BEGIN:VCARD\nVERSION:3.0\nFN:Northwind Cafe\nURL:https://northwind.example/locations/12345678\nEND:VCARD");
  QCOMPARE(match(plainVcard,{"email","phone","ip","card","key"}),quickRedact::CodeMatch{});
  // MECARD.
  const QString mecard=QStringLiteral("MECARD:N:Lindqvist,Maren;TEL:+14155550192;EMAIL:maren.lindqvist@northwind.example;URL:https\\://northwind.example;;");
  QCOMPARE(match(mecard,{"email"}),(quickRedact::CodeMatch{0,"email","email"}));
  QCOMPARE(match(mecard,{"phone"}),(quickRedact::CodeMatch{0,"phone","phone"}));
  QCOMPARE(match(mecard,{"ip","card","key"}),quickRedact::CodeMatch{});
  QCOMPARE(match(mecard,{"name"},quickRedact::Sources{"mlindqvist","Maren Lindqvist",{},{}}),(quickRedact::CodeMatch{0,"name","name"}));
  QCOMPARE(match("MECARD:N:Northwind Cafe;URL:https\\://northwind.example;;",{"email","phone","ip","card","key"}),quickRedact::CodeMatch{});
  // mailto: and tel:.
  QCOMPARE(match("mailto:maren.lindqvist@northwind.example?subject=Hello",{"email"}),(quickRedact::CodeMatch{0,"email","email"}));
  QCOMPARE(match("mailto:maren.lindqvist@northwind.example",{"phone","ip","card","key"}),quickRedact::CodeMatch{});
  QCOMPARE(match("tel:+14155550192",{"phone"}),(quickRedact::CodeMatch{0,"phone","phone"}));
  QCOMPARE(match("tel:+1-415-555-0192;ext=101",{"phone"}),(quickRedact::CodeMatch{0,"phone","phone"}));
  QCOMPARE(match("tel:+14155550192",{"email","ip","card","key"}),quickRedact::CodeMatch{});
  // SEPA payment QR code (GiroCode / EPC).
  const QString giro=QStringLiteral("BCD\n002\n1\nSCT\nCOBADEFFXXX\nLukas Weber\nDE89370400440532013000\nEUR42.50");
  QCOMPARE(match(giro,{"card"}),(quickRedact::CodeMatch{0,"card","payment"}));
  QCOMPARE(match(giro,everything),(quickRedact::CodeMatch{0,"card","payment"}));
  QCOMPARE(match(giro,{"email","phone","ip","key"}),quickRedact::CodeMatch{});
  QCOMPARE(match(giro,{"name"},quickRedact::Sources{"lweber","Lukas Weber",{},{}}),(quickRedact::CodeMatch{0,"name","name"}));
  // SEPA Instant with empty BIC (v002 allows omitted BIC).
  QCOMPARE(match("BCD\n002\n1\nINST\n\nLukas Weber\nDE89370400440532013000",{"card"}),(quickRedact::CodeMatch{0,"card","payment"}));
  // IP host URL and phone/email URLs.
  QCOMPARE(match("http://192.168.10.25:8080/admin",{"ip"}),(quickRedact::CodeMatch{0,"ip","ip"}));
  QCOMPARE(match("http://[2001:db8::1]/status",{"ip"}),(quickRedact::CodeMatch{0,"ip","ip"}));
  QCOMPARE(match("https://wa.me/14155550192",{"phone"}),(quickRedact::CodeMatch{0,"phone","phone"}));
  QCOMPARE(match("https://example.com/invite?email=maren.lindqvist%40northwind.example",{"email"}),(quickRedact::CodeMatch{0,"email","email"}));
  // Existing 2FA and Wi-Fi secrets keep their kinds under key, winning over email on otpauth.
  const auto seed=QString("JBSWY3DP")+"EHPK3PXP";
  QCOMPARE(match("otpauth://totp/Example:maren@northwind.example?secret="+seed,everything),(quickRedact::CodeMatch{0,"key","otp"}));
  QCOMPARE(match("WIFI:T:WPA;S:HomeNet;P:"+QString("orchard")+"-lantern;;",everything),(quickRedact::CodeMatch{0,"key","wifi"}));
  // Ordinary QR codes MUST stay uncovered even with all categories enabled.
  for(const QString& ordinary:{
   QStringLiteral("https://example.com/menu"),
   QStringLiteral("https://put.gd/docs/guide"),
   QStringLiteral("https://github.com/org/repo/actions/runs/1714797062"),
   QStringLiteral("https://example.com/products/12345678?id=4155550192"),
   QStringLiteral("https://example.com/order?id=4111111111111111"),
   QStringLiteral("https://example.com/releases/1.2.3.4/notes"),
   QStringLiteral("https://mastodon.social/@northwind"),
   QStringLiteral("WIFI:T:nopass;S:Cafe12345678;P:;;"),
   QStringLiteral("Table 12, ask for the wine list"),
   QStringLiteral("geo:37.7749,-122.4194"),
   QStringLiteral("BEGIN:VEVENT\nSUMMARY:Team Lunch\nDTSTART:20260415T120000Z\nDTEND:20260415T130000Z\nUID:12345678@calendar.example.com\nLOCATION:Northwind Cafe\nEND:VEVENT"),
  }){
   QCOMPARE(match(ordinary,everything),quickRedact::CodeMatch{});
  }
  // Batch matchCodes shares one PatternMatcher call for remaining unmatched codes.
  int matcherCalls=0;
  const quickRedact::PatternMatcher counter=[&](const QStringList& subjects,const quickRedact::Breaks& breaks,const QStringList& pats){
   ++matcherCalls;
   QList<quickRedact::PatternOutcome> outcomes;
   quickRedact::matchPatterns(subjects,pats,[&](quickRedact::PatternOutcome o){outcomes.append(std::move(o));},breaks);
   return outcomes;
  };
  const auto batch=quickRedact::matchCodes({vcard,"https://example.com/menu","TICKET-9988"},
   {"email","list"},quickRedact::Sources{{},{},{},{R"(TICKET-\d+)"}},2000,nullptr,counter);
  QCOMPARE(matcherCalls,1);
  QCOMPARE(batch.codeMatches.size(),2);
  QCOMPARE(batch.codeMatches.at(0),(quickRedact::CodeMatch{0,"email","email"}));
  QCOMPARE(batch.codeMatches.at(1),(quickRedact::CodeMatch{2,"list","list"}));
 }
 void numbersStopAtColumnGaps() {
  const auto row=[](const QList<QPair<QString,int>>& cells){QList<RecognizedWord> out;int x=0;for(const auto& [text,gap]:cells){out.append({text,QRect(x,0,int(text.size())*8,20),90,0});x+=int(text.size())*8+gap;}return out;};
  // A week of a month view, cells three characters apart: neither a card (Luhn holds) nor a phone.
  QCOMPARE(found(row({{"19",24},{"20",24},{"21",24},{"22",24},{"23",24},{"24",24},{"25",24}}),all),QStringList{});
  // An access log's status and size in columns.
  QCOMPARE(found(row({{"200",40},{"5123",8}}),all),QStringList{});
  // Two spaces in a monospace font stay a join.
  QCOMPARE(found(row({{"4111",16},{"1111",16},{"1111",16},{"1111",8}}),QStringList{"card"}),QStringList{"card: 4111 1111 1111 1111"});
  // Wide, even gaps: one card.
  QCOMPARE(found(row({{"4111",40},{"1111",40},{"1111",40},{"1111",8}}),QStringList{"card"}),QStringList{"card: 4111 1111 1111 1111"});
  // A reference number a column before a card.
  QCOMPARE(found(row({{"12",60},{"4111",8},{"1111",8},{"1111",8},{"1111",8}}),QStringList{"card"}),QStringList{"card: 4111 1111 1111 1111"});
  // A card with one wider gap (a box a little off) is still a card (Sol on #1957).
  QCOMPARE(found(row({{"4111",8},{"1111",24},{"1111",8},{"1111",8}}),QStringList{"card"}),QStringList{"card: 4111 1111 1111 1111"});
  // #3028: so is one with a digit read twice, but not the cells of a table.
  QCOMPARE(found(row({{"6011",40},{"00009",40},{"9013",40},{"9424",8}}),QStringList{"card"}),QStringList{"card: 6011 00009 9013 9424"});
  QCOMPARE(found(row({{"6011",8},{"00009",24},{"9013",8},{"9424",8}}),QStringList{"card"}),QStringList{"card: 6011 00009 9013 9424"});
  QCOMPARE(found(row({{"6011",8},{"00009",120},{"9013",8},{"9424",8}}),QStringList{"card"}),QStringList{});
  QCOMPARE(found(row({{"3000",40},{"3100",40},{"3200",40},{"33000",8}}),QStringList{"card"}),QStringList{});
  // The values of a free row sit in columns under free's header, each an unbroken count; the same row
  // without the header is a pane beside a phone column (Sol on #1957), and its numbers stay phones.
  {auto mem=row({{"Mem:",40},{"16303428",40},{"8123456",40},{"1234567",8}});
   QCOMPARE(found(mem,QStringList{"phone"}).size(),qsizetype(3));
   auto header=row({{"total",80},{"used",40},{"free",8}});
   for(auto& w:mem){w.line=1;w.rect.translate(0,30);}
   header.append(mem);
   QCOMPARE(found(header,all),QStringList{});
   // ...also with the label's colon read as its own word (m74: Mem : 32755180 3379508 ...).
   auto split=row({{"total",80},{"used",40},{"free",8}});
   auto mem2=row({{"Mem",4},{":",40},{"32755180",40},{"3379508",40},{"8842284",40},{"1013460",8}});
   for(auto& w:mem2){w.line=1;w.rect.translate(0,30);}
   split.append(mem2);
   QCOMPARE(found(split,all),QStringList{});}
  // A clipped cell's box overlapping the card, or touching it, is another field.
  QCOMPARE(found(row({{"6677",8},{"7068",-20},{"5193",8},{"8349",8},{"3122",8},{"9635",8}}),QStringList{"card"}),QStringList{"card: 5193 8349 3122 9635"});
  QCOMPARE(found(row({{"6011",8},{"0293",8},{"7603",8},{"0105",1},{"23",8}}),QStringList{"card"}),QStringList{"card: 6011 0293 7603 0105"});
 }
 void aTokenTakesOnlyALineAWrapLeaves() {
  const auto token=QString("gh")+"p_"+"aB3dE5fG7hJ9kL1mN3pQ"+"5rS7tU9vW";
  const auto page=[&](int dx,int dy){auto out=words("Your token "+token+" | 1xY3zA5bC7");out.last().rect.translate(dx,dy);return out;};
  QCOMPARE(found(page(0,0),QStringList{"key"}),QStringList{"key: "+token+" 1xY3zA5bC7"});
  QCOMPARE(found(page(0,350),QStringList{"key"}),QStringList{"key: "+token});
  QCOMPARE(found(page(600,0),QStringList{"key"}),QStringList{"key: "+token});
  // Sol on #1863: word boxes are shorter than the line pitch (rows 50 px apart, boxes 20 px high)...
  QCOMPARE(found(page(0,20),QStringList{"key"}),QStringList{"key: "+token+" 1xY3zA5bC7"});
  // ...and a wide gap between words above is no character width.
  auto spread=page(0,0);spread[2].rect.translate(400,0);spread.last().rect.translate(60,0);
  QCOMPARE(found(spread,QStringList{"key"}),QStringList{"key: "+token});
 }
 void aNewAssignmentIsNoWrappedRemainder() {
  const auto secret=QString("wJalrXUtnFEMI/K7MDENG/")+"bPxRfiCYzK9q2Lm4ab";
  const auto session=QString("SESSION_SECRET=")+"q9Lm2Vx7Tz4Rb8Nc1Kp6";
  QCOMPARE(found(words("3 AWS_SECRET_ACCESS_KEY="+secret+" | 4 "+session+" | 5 PORT=8080"),QStringList{"key"}).first(),"key: 3 AWS_SECRET_ACCESS_KEY="+secret);
  QCOMPARE(found(words("AWS_SECRET_ACCESS_KEY="+secret+" | "+session),QStringList{"key"}).first(),"key: AWS_SECRET_ACCESS_KEY="+secret);
  // A line number recognition misread as a sign ("&" for 8) still starts a new line.
  QCOMPARE(found(words("7 AWS_SECRET_ACCESS_KEY="+secret+" | & "+session),QStringList{"key"}).first(),"key: 7 AWS_SECRET_ACCESS_KEY="+secret);
  QCOMPARE(found(words("AWS_SECRET_ACCESS_KEY="+secret+" | Xc4Vb9Nm1QwEr3Ty8Ui5=="),QStringList{"key"}),QStringList{"key: AWS_SECRET_ACCESS_KEY="+secret+" Xc4Vb9Nm1QwEr3Ty8Ui5=="});
  // Sol on #1901: padding before closing punctuation is a remainder's end; an empty assignment and a
  // digest line are not remainders.
  QCOMPARE(found(words("KEY=\""+secret+" | Xc4Vb9Nm1QwEr3Ty8Ui5=\","),QStringList{"key"}),QStringList{"key: KEY=\""+secret+" Xc4Vb9Nm1QwEr3Ty8Ui5=\","});
  QCOMPARE(found(words("AWS_SECRET_ACCESS_KEY="+secret+" | DATABASE_URL="),QStringList{"key"}),QStringList{"key: AWS_SECRET_ACCESS_KEY="+secret});
  QCOMPARE(found(words("AWS_SECRET_ACCESS_KEY="+secret+" | DATABASE_URL=\"\""),QStringList{"key"}),QStringList{"key: AWS_SECRET_ACCESS_KEY="+secret});
  QCOMPARE(found(words("KEY=\""+secret+" | Xc4Vb9Nm1QwEr3Ty8Ui5==\u201D // note"),QStringList{"key"}),QStringList{"key: KEY=\""+secret+" Xc4Vb9Nm1QwEr3Ty8Ui5==\u201D"});
  QCOMPARE(found(words("AWS_SECRET_ACCESS_KEY="+secret+" | DEBUG_MODE = 0"),QStringList{"key"}),QStringList{"key: AWS_SECRET_ACCESS_KEY="+secret});
  // #1914: an inline comment after padding read as its own word, and an empty detached assignment.
  QCOMPARE(found(words("KEY="+secret+" | Xc4Vb9Nm1QwEr3Ty8Ui5 = # development"),QStringList{"key"}),QStringList{"key: KEY="+secret+" Xc4Vb9Nm1QwEr3Ty8Ui5 ="});
  QCOMPARE(found(words("AWS_SECRET_ACCESS_KEY="+secret+" | DATABASE_URL = # dev"),QStringList{"key"}),QStringList{"key: AWS_SECRET_ACCESS_KEY="+secret});
  QCOMPARE(found(words("KEY=\""+secret+" | Xc4Vb9Nm //Q1WEr3Ty8Ui5==\""),QStringList{"key"}),QStringList{"key: KEY=\""+secret+" Xc4Vb9Nm //Q1WEr3Ty8Ui5==\""});
  QCOMPARE(found(words("AWS_SECRET_ACCESS_KEY="+secret+" | DATABASE_URL ="),QStringList{"key"}),QStringList{"key: AWS_SECRET_ACCESS_KEY="+secret});
  QCOMPARE(found(words("KEY="+secret+" | shaB7m2QaK8V= # dev"),QStringList{"key"}),QStringList{"key: KEY="+secret+" shaB7m2QaK8V="});
  QCOMPARE(found(words("KEY="+secret+" | Xc4Vb9Nm1QwEr3Ty8Ui5 ="),QStringList{"key"}),QStringList{"key: KEY="+secret+" Xc4Vb9Nm1QwEr3Ty8Ui5 ="});
  QCOMPARE(found(words("KEY="+secret+" | shaB7m2QaK8V="),QStringList{"key"}),QStringList{"key: KEY="+secret+" shaB7m2QaK8V="});
  QCOMPARE(found(words("KEY=\""+secret+" | shaB7m2QaK8V\""),QStringList{"key"}),QStringList{"key: KEY=\""+secret+" shaB7m2QaK8V\""});
  QCOMPARE(found(words("AWS_SECRET_ACCESS_KEY="+secret+" | SHA1 "+QString("efd984b6b1813c2c344524c7")+"8d8f21a76afb9fab"),QStringList{"key"}),QStringList{"key: AWS_SECRET_ACCESS_KEY="+secret});
 }
 void namesAndListsMatchTheirSpellings_data() {
  QTest::addColumn<QString>("page");QTest::addColumn<QStringList>("categories");QTest::addColumn<quickRedact::Sources>("sources");QTest::addColumn<QStringList>("expected");
  const QStringList name{"name"},list{"list"};
  const auto me=account("phudson","Patrick Hudson");const auto entry=terms({"Patrick Hudson"});
  // The Patrick Hudson table: as a list entry and as the account's name.
  for(const auto& [row,page,marked]:QList<std::tuple<const char*,QString,QString>>{
   {"spaced","My name is Patrick Hudson","Patrick Hudson"},{"dashed","my github username is patrick-hudson","patrick-hudson"},
   {"underscored","user patrick_hudson here","patrick_hudson"},{"run together","PatrickHudson","PatrickHudson"},
   {"before an @","mail patrick.hudson@x.io today","patrick.hudson@x.io"},{"i read as l","Signed in as Patrlck Hudson","Patrlck Hudson"},
   {"split by recognition","by patrick- hudson","patrick- hudson"},{"a spaced dash","Patrick - Hudson wrote","Patrick - Hudson"},
   {"curly apostrophe","Patrick Hudson’s notes","Patrick Hudson’s"}}){
   QTest::addRow("list entry: %s",row)<<page<<list<<entry<<QStringList{"list: "+marked};
   QTest::addRow("name: %s",row)<<page<<name<<me<<QStringList{"name: "+marked};
  }
  QTest::newRow("name: a misread login in a home folder")<<"cat /home/lvates/.config/app.conf /Users/lyatcs: /home/lyats/x"<<name<<account("lyates",{})<<QStringList{"name: /home/lvates/.config/app.conf","name: /Users/lyatcs:","name: /home/lyats/x"};
 }
 void namesAndListsMatchTheirSpellings() {
  QFETCH(QString,page);QFETCH(QStringList,categories);QFETCH(quickRedact::Sources,sources);QFETCH(QStringList,expected);
  const auto candidates=words(page);
  const auto result=quickRedact::find(candidates,categories,sources);
  QCOMPARE(found(candidates,result),expected);QCOMPARE(result.skippedPatterns,QList<int>{});
 }
 void aSecretsNameReadInTwo_data() {
  QTest::addColumn<QString>("left");QTest::addColumn<QString>("right");QTest::addColumn<int>("gap");QTest::addColumn<bool>("secret");
  for(const auto& [left,right]:{std::pair{"api_","key="},{"api","_key="},{"ap1_","key="},{"pr1vate_","key:"},{"+api_","key="},{"“api_","key="}})QTest::addRow("%s %s",left,right)<<QString(left)<<QString(right)<<3<<true;
  for(const auto& [left,right]:{std::pair{"public_","key="},{"sort_","key="},{"api","key_count="}})QTest::addRow("%s %s",left,right)<<QString(left)<<QString(right)<<3<<false;
  for(const auto& [left,right]:{std::pair{"private","_key="},{"-api","+_key="}})QTest::addRow("%s and %s",left,right)<<QString(left)<<QString(right)<<8<<false;
  QTest::newRow("a diff's next line")<<"api_"<<"+key="<<3<<false;
  QTest::newRow("a quoted name beside a word")<<"account"<<"\"_key\":"<<3<<false;
 }
 void aSecretsNameReadInTwo() {
  QFETCH(QString,left);QFETCH(QString,right);QFETCH(int,gap);QFETCH(bool,secret);
  const auto value=right+"hK7mQ2xR9v";
  const auto row=[&](QPoint at){return QList<RecognizedWord>{{left,QRect(100,0,int(left.size())*8,20),90,0},{value,QRect(at,QSize(int(value.size())*8,20)),90,0}};};
  const QPoint beside(100+int(left.size())*8+gap,0);
  QCOMPARE(found(row(beside),QStringList{"key"}).join(' ').contains("hK7mQ2xR9v"),secret);
  // On another row, read as the same line beside the taller text of another window, it is a name of its own.
  for(const QPoint at:{QPoint(0,14),beside+QPoint(0,14)}){
   auto rows=row(at);rows.append({"Draft",QRect(600,0,120,40),90,0});
   QVERIFY(!found(rows,QStringList{"key"}).join(' ').contains("hK7mQ2xR9v"));
  }
 }
 void anEmailCutAtItsMarks_data() {
  QTest::addColumn<QString>("line");QTest::addColumn<QStringList>("expected");
  for(const auto* line:{"corpus~@gra~nite.example.com","corpus~@example~.invalid","nadia+news~@tidewat~er.example.net","<ines.larkspur~@foxglove.~inval~id>","<ines.larkspur~@foxglove.~in~valid>","corpus~@harbor.~in~fo","jobs~@la~ntern.org,",
    "yuki-hollis@ mx.copperleaf.example","<fmensah@ mail.papermoon.org>","milo~+lists@tidewater.example.com","<elena~+lists@example.invalid>","corin+~shop@starling.example.com","<corin+~shop@starling.example.com>","tomas~+~news@papermoon.example.com","tomas~+lists@redwood.exa~mple.net","<agnes~-mensah@wexley.example.com>"})
   QTest::newRow(line)<<QString(line)<<QStringList{"email: "+QString(line).replace('~',' ')};
  // Beside an address or a mention, but no part of an address.
  QTest::newRow("a product's name")<<"Disney+~help@example.com"<<QStringList{"email: help@example.com"};
  QTest::newRow("a plus sign and an address")<<"notes + help@example.com"<<QStringList{"email: help@example.com"};
  QTest::newRow("a language")<<"c++~help@example.com"<<QStringList{"email: help@example.com"};
  QTest::newRow("a product's name in brackets")<<"(Disney+~help@example.com)"<<QStringList{"email: help@example.com)"};
  QTest::newRow("a name before an address")<<"yuki@ ada@example.com"<<QStringList{"email: ada@example.com"};
  QTest::newRow("a name before an address with a dot")<<"yuki@ ada.smith@example.com"<<QStringList{"email: ada.smith@example.com"};
  QTest::newRow("a name and a wide gap")<<"yuki@_mx.copperleaf.example"<<QStringList{};
  for(const auto* line:{"Ask~@petra~about~it.","or~@tomas~then~example.com","Ask~@petra~or~studio.dev","ping~@milo~first.~At~noon","ask~@petra.~it~works","ping~@milo.~at~noon","thanks~@milo.falcon.~in~chat","ask~@petra.~email~works","ping~@milo~first.~email~works","ASK~@PETRA.~IT~WORKS","frag~@petra.~es~geht","merci~@petra.~de~rien","Ask~@petra.~studio.dev~is~down","20@ 5120","3@ days)","deploy@ main.cpp","Ask~@petra later"})
   QTest::newRow(line)<<QString(line)<<QStringList{};
 }
 void anEmailCutAtItsMarks() {
  QFETCH(QString,line);QFETCH(QStringList,expected);
  QList<RecognizedWord> row;int x=20;QString word;
  const auto put=[&](int gap){row.append({word,QRect(x,0,int(word.size())*8,20),90,0});x+=int(word.size())*8+gap;word.clear();};
  for(const auto c:std::as_const(line)){if(c=='~')put(3);else if(c==' ')put(12);else if(c=='_')put(16);else word+=c;}
  put(0);
  QCOMPARE(found(row,QStringList{"email"}),expected);
 }
 void detachedRealEmailsKeepTheirWholeCover() {
  // Include uncommon root labels: a short common-ending list would expose these.
  for(const auto* suffix:{"com","org","net","fr","co.uk","museum","photography","travel","zip","example","test"}){
   const QString address=QStringLiteral("liv14 @tidewater.")+QLatin1String(suffix);
   for(const auto& categories:QList<QStringList>{{"email"},all}){
    const auto expected=QStringList{"email: "+address};
    QCOMPARE(found(words(address),categories),expected);
    QCOMPARE(found(words(QStringLiteral("liv14 | @tidewater.")+QLatin1String(suffix)),categories),expected);
   }
  }
  QCOMPARE(found(words("liv14 @tidewater.com(primary)"),{"email"}),QStringList{"email: liv14 @tidewater.com(primary)"});
  QCOMPARE(found(words("liv14@tidewater.com(\"primary\")"),{"email"}),QStringList{"email: liv14@tidewater.com(\"primary\")"});
  QCOMPARE(found(words("liv14 @tidewater.com(\"primary\")"),{"email"}),QStringList{"email: liv14 @tidewater.com(\"primary\")"});
  QCOMPARE(found(words("from liv14 @tidewater.com(\"primary\")"),{"email"}),QStringList{"email: liv14 @tidewater.com(\"primary\")"});
  QCOMPARE(found(words("from liv14 | @tidewater.com(\"primary\")"),{"email"}),QStringList{"email: liv14 @tidewater.com(\"primary\")"});
  for(const auto* after:{"@milo.falcon","@tidewater.org(backup)","class of 2026","class schedule"})
   QCOMPARE(found(words(QStringLiteral("liv14 | @tidewater.com(primary) | ")+QLatin1String(after)),{"email"}),QStringList{"email: liv14 @tidewater.com(primary)"});
  QCOMPARE(found(words("import contacts for liv14 | @tidewater.com(primary)"),{"email"}),QStringList{"email: liv14 @tidewater.com(primary)"});
  // A whole address with a private ending never needs this join heuristic.
  QCOMPARE(found(words("liv14@tidewater.falcon"),{"email"}),QStringList{"email: liv14@tidewater.falcon"});
 }
 void emailFragmentsMustShareAVisualRow() {
  const QList<RecognizedWord> comma{{"ingrid_gladwell@larchwood,",QRect(25,10,130,10),88,0},
   {"it",QRect(155,24,12,10),88,0}};
  const QList<RecognizedWord> sign{{"greta-nightingale",QRect(25,10,90,10),88,0},
   {"@",QRect(45,24,6,10),88,0},{"thornbury.de",QRect(52,24,70,10),88,0}};
  QCOMPARE(found(comma,{"email"}),QStringList{});
  QCOMPARE(found(sign,{"email"}),QStringList{});
 }
 void aCleanEmailCanHaveASmallerRawBox() {
  QList<RecognizedWord> reading{{"mei@amberpostfr",QRect(22,14,90,19),90,0}};
  const QRect clean(20,14,98,13),paddedLine(17,26,104,4);
  QVERIFY(found(reading,{"email"}).isEmpty());
  quickRedact::confirmUnderlinedEmails(reading,{{"mei@amberpost.fr",clean,90,0}},{paddedLine});
  QCOMPARE(found(reading,{"email"}),QStringList{"email: mei@amberpostfr"});
 }
 void aColumnShowsAGarbledDomain() {
  const QStringList email{"email"};
  const auto page=[](const QStringList& column){return words(column.join(" Cork | "));};
  const auto all=[](const QStringList& column){QStringList out;for(const auto& word:column)out.append("email: "+word);return out;};
  for(const auto& column:{QStringList{"ada@saltmarsh.invalid","silas@saltmarsh.invalid","liv@saltmarshinvl","mei@saltnarshjnvald","kai@saltmarsh,lnvaid"},QStringList{"ada@rowanporchjnvalid","liv@rwanporchjnvalid","kai@rowanporchjnvalid","mei@rowanporchjnyalid"},QStringList{"ada@mossmailjt","liv@mossmailjit","mei@mossmaljit"},QStringList{"ada@mail.net","liv@post.net","mei@saltmarshtest","kai@saltmarsh,test"}})
   QCOMPARE(found(page(column),email),all(column));
  // The company's own name as a host, another host and hosts with a hyphen are none, and neither is a dojo.
  QCOMPARE(found(words("ada@saltmarsh.test Cork | hugo@saltmarsh.test Riga paid | liv@saltmarsh | mei@workstation | kai@saltmarsh-nas | silas@saltmarsh-de"),email),(QStringList{"email: ada@saltmarsh.test","email: hugo@saltmarsh.test"}));
  QCOMPARE(found(page({"ada@codingdojo","liv@codingdojo","mei@codingdojo"}),email),QStringList{});
  QCOMPARE(found(page({"ada@mail.net","liv@post.net","vite@v2latest","mei@contest","mei@protest","mei@unittest"}),email),(QStringList{"email: ada@mail.net","email: liv@post.net"}));
  // Nor are other hosts with the company's name, files at it, or short hosts in "jo". With a third name there the column of one domain counts.
  for(const auto* end:{"net","io","org"}){
   const QStringList whole{QStringLiteral("ada@saltmarsh.%1").arg(end),QStringLiteral("hugo@saltmarsh.%1").arg(end)};
   for(const auto* host:{"ada@saltmarsh1","ada@saltmarshdb","ada@saltmarshnas","ada@saltmarsh,yes","ada@saltmarsh.png","ada@saltmarsh.ico","mei@navajo","mei@tojo"})
    QCOMPARE(found(page(whole+QStringList{host}),email).join('|'),all(whole).join('|'));
  }
  // A line that ends in the middle of a domain joins the next one.
  QCOMPARE(found(words("ada@mail.net Cork | hugo@post.net Riga | kai@build-test | .com paid"),email),(QStringList{"email: ada@mail.net","email: hugo@post.net","email: kai@build-test .com"}));
  // Nor does a domain count outside its column.
  QCOMPARE(found(words("ada@saltmarsh.test Cork | hugo@saltmarsh.test Riga | Porto paid liv@saltmarshtst"),email),(QStringList{"email: ada@saltmarsh.test","email: hugo@saltmarsh.test"}));
 }
 void anAddressWithoutItsAtSign_data() {
  QTest::addColumn<QString>("page");QTest::addColumn<QStringList>("expected");
  const auto rows=[](const QString& page,const QStringList& matches){QTest::newRow(qPrintable(page))<<page<<matches;};
  const QString list=QStringLiteral("ada@mail.example some more plain words | liv@post.example.org some more plain words | ");const QStringList both{"email: ada@mail.example","email: liv@post.example.org"};
  for(const auto* word:{"noor~@~mail.example","noor~@~mail,example","noor@~mail,example","noor~@mail,example","noor~@~mailexample","|noor~@~post,example.org","__noor.h~@mail,example","(noor~@~mail.example),","noor~@~web.com","noor=@mail,example","noor~@web~example","noor@~web.~org"})
   rows(list+word+" Riga",both+QStringList{QStringLiteral("email: ")+QString(word).replace('~',' ').replace('=',' ')});
  // A name no sentence has may stand a little further off.
  rows(list+"noor.h=@~mail,example Riga",both+QStringList{"email: noor.h @ mail,example"});
  // Split addresses make the column too.
  rows("ada~@~mail.example some more plain words | liv~@~post.example some more plain words | noor~@~web,example Riga",{"email: ada @ mail.example","email: liv @ post.example","email: noor @ web,example"});
  // The "@" as a letter or digit, before a domain of the column.
  for(const auto* word:{"noorQmail.example","noor.hcpost.example.org","noor-hollisapost.example.org","noor0mail.example","noorGmailexample","noorepost.exanple.orq"})
   rows(list+word+" Riga",both+QStringList{QStringLiteral("email: ")+word});
  // Notes, prices, versions and prompts, with real spaces or with narrow ones.
  for(const auto* word:{"lunch @ mail.example","lunch @ noon","lunch~@~noon","lunch~@~reception","3~@~4.50","3 @ 4.50","v2.1~@~18.2.0","mei~@~laptop:","2026-12-22~@~10.30","lunch=@~mail.example","lunch=@~noon~example","ask=@noor~info","ask=@noor~org","ask~@noor example","mei~@~laptop: example","mei~@~laptop:~$ org","lunch~@~noon example","v2.1~@~18.2.0 example","ask~@noor. example","lunch~@~noon, example","v2.1 @noor. org"})
   rows(list+word,both);
  // Websites, hosts and files, also at an address's own domain.
  for(const auto* word:{"mail.example","www.mail.example","docs.mail.example","mymail.example","gomail.example","208gomail.example","www.email.example","docs.email.example","shop-email.example","www.freemail.example","web01.epost.example.org","shop-mail.example","https://mail.example","openGarage.example","notes.example.json","invoice.pdf","budget.org","web01.post.example.org","corinQstone.example"})
   rows(list+word,both);
  // No column of addresses, or another column.
  rows("ada@mail.example some more plain words | noor~@~mail,example | noorQmail.example",{"email: ada@mail.example"});
  rows("some ada@mail.example words | some liv@post.example words | noorQmail.example",{"email: ada@mail.example","email: liv@post.example"});
 }
 void anAddressWithoutItsAtSign() {
  QFETCH(QString,page);QFETCH(QStringList,expected);
  auto candidates=words(page.replace('~'," ~ ").replace('='," = "));
  for(int i=1;i<candidates.size();++i){
   const auto mark=candidates.at(i).text;if(mark!=QLatin1String("~")&&mark!=QLatin1String("="))continue;
   const int line=candidates.at(i).line,shift=candidates.at(i-1).rect.right()+1+(mark==QLatin1String("~")?3:6)-candidates.at(i+1).rect.left();
   candidates.removeAt(i);
   for(auto k=i;k<candidates.size()&&candidates.at(k).line==line;++k)candidates[k].rect.translate(shift,0);
  }
  QCOMPARE(found(candidates,quickRedact::find(candidates,{"email"},{})),expected);
 }
 void anAddressCutInAColumn() {
  auto page=words("ada@mail.example Cork | liv@mail.example Porto | petra kestrel@mailexauple Riga | petra kestrel@mailexauple Riga");
  // The first cut is as wide as an underscore, the second a real space's width and more.
  for(auto& word:page)if(word.line==3&&word.text!="petra")word.rect.translate(30,0);
  QCOMPARE(found(page,quickRedact::find(page,{"email"},{})),(QStringList{"email: ada@mail.example","email: liv@mail.example","email: kestrel@mailexauple"}));
  // One address at each of the two edges is no column.
  page=words("ada@mail.example Cork | petra kestrel@mailexauple Riga | Porto liv@mail.example");
  const auto edge=page.at(3).rect.left();
  for(auto& word:page)if(word.text.startsWith("liv"))word.rect.moveLeft(edge);
  QCOMPARE(found(page,quickRedact::find(page,{"email"},{})),(QStringList{"email: ada@mail.example","email: liv@mail.example"}));
 }
 void runawayPatternIsSkipped() {
  const auto page="JIRA-7 "+QString(5000,'a')+"b TICKET9 | "+QString(40,'a')+"b";
  const auto candidates=words(page);
  quickRedact::Result result;
  result=quickRedact::find(candidates,{"list"},patterns({R"(\bJIRA-\d+\b)","(a+)+$",R"(\bTICKET\d+\b)"}),2000);
  QCOMPARE(found(candidates,result),(QStringList{"list: JIRA-7","list: TICKET9"}));
  QCOMPARE(result.skippedPatterns,QList<int>{1});
 }
 void patternsReachTheNextLine() {
  const auto wrap=words("Then we used quick | redact on the capture");
  QCOMPARE(found(wrap,quickRedact::find(wrap,{"list"},patterns({R"((?i)\bquick\sredact\b)"}))),QStringList{"list: quick redact"});
  QCOMPARE(found(wrap,quickRedact::find(wrap,{"list"},patterns({"quick redact"}))),QStringList{});
  const auto three=words("one ID- | 42 | and | ID- | x | 7");
  QCOMPARE(found(three,quickRedact::find(three,{"list"},patterns({R"(ID-\s\d+)",R"(ID-\s\w\s\d)"}))),QStringList{"list: ID- 42"});
  // A hit inside one line is claimed once, from the line: the pair adds none.
  const auto inside=words("JIRA-1 JIRA-2 | JIRA-3");
  const auto result=quickRedact::find(inside,{"list"},patterns({R"(JIRA-\d)"}));
  QCOMPARE(found(inside,result),(QStringList{"list: JIRA-1","list: JIRA-2","list: JIRA-3"}));
 }
 void anEmptyRetryIsNeverAHit() {
  QList<quickRedact::PatternOutcome> out;
  quickRedact::matchPatterns({"a JIRA-1"},{R"((?=a)|a\K|JIRA-\d)"},[&](quickRedact::PatternOutcome outcome){out.append(outcome);});
  QCOMPARE(out.size(),1);QVERIFY(out.first().finished);
  QCOMPARE(out.first().hits,(QList<quickRedact::PatternHit>{{0,2,6}}));
 }
 void stripePublishableDoesNotAbsorbUnprefixedSecrets() {
  const auto publishable=QString("pk")+"_live_"+"51VEWWvHWLlOupEdQRNvTZ07KS22Md1";
  const auto hex=QStringLiteral("918273645501928374650192837465abcdef91827364550192837465abcdef12");
  for(const auto& separator:{QStringLiteral(" "),QStringLiteral(" for testing staging deployments ")}){
   auto candidates=words(publishable+separator+hex);
   for(int i=1;i<candidates.size();++i)candidates[i].rect.translate(-5*i,0);
   const auto matches=quickRedact::find(candidates,QStringList{"key"});
   QVERIFY(std::any_of(matches.cbegin(),matches.cend(),[&](const auto& match){return match.words.contains(int(candidates.size())-1);}));
   QVERIFY(std::none_of(matches.cbegin(),matches.cend(),[](const auto& match){return match.words.contains(0);}));
  }
 }
 void secretMaskLeavesPublishableNeighbourReadable() {
  const auto publicKey=QString("pk")+"_live_"+"51VEWWvHWLlOupEdQRNvTZ07KS22Md1OXbXWv5bVFQII5SBGHsW3TbeJfMB5bHr2b";
  const auto secret=QString("rk")+"_te"+"st_"+"7mQ3wK6sJ8vR2zL5nD4pX9bT";
  const QRect secretBox(420,30,int(secret.size())*8,20);
  const QList<RecognizedWord> row{{"STRIPE_PUBLISHABLE_KEY="+publicKey,QRect(10,30,404,20),90,0},{secret,secretBox,90,0}};
  QImage image(720,80,QImage::Format_RGB32);
  image.fill(Qt::white);
  const QRect lastPublicInk(405,34,6,12);
  {
   QPainter painter(&image);
   painter.fillRect(lastPublicInk,Qt::black);
   painter.fillRect(QRect(422,34,6,12),Qt::black);
  }
  const auto matches=quickRedact::find(row,QStringList{"key"});
  QCOMPARE(matches.size(),1);
  const auto mark=quickRedact::markBoxes(row,matches.first(),image.rect(),image).first().mark;
  QVERIFY(mark.contains(secretBox));
  QVERIFY(!mark.intersects(lastPublicInk));
  // An ink stroke just outside the matched box could belong to the secret.
  const QRect clippedSecret(416,34,2,12);
  {
   QPainter painter(&image);
   painter.fillRect(clippedSecret,Qt::black);
  }
  const auto clipped=quickRedact::markBoxes(row,matches.first(),image.rect(),image).first().mark;
  QVERIFY(clipped.contains(clippedSecret));
 }
 void marksNeverStopInsideTheMatch() {
  const auto page=[](QImage::Format format,QRgb paper){QImage image(200,60,format);image.fill(paper);return image;};
  const auto ink=[](QImage& image,int x0,int x1,int y0,int y1){for(int x=x0;x<=x1;++x)for(int y=y0;y<=y1;++y)image.setPixel(x,y,qRgba(0,0,0,255));};
  const auto right=[](const QList<RecognizedWord>& row,const QImage& image){return quickRedact::markBoxes(row,{"list",{0}},image.rect(),image).first().mark.right();};
  // "abcd" with its box ending at 99 (10 px glyphs, a 15 px margin); its last
  // glyph's ink is at 103-105 after a 3 px gap; the neighbour's ink starts at 107.
  QImage wide=page(QImage::Format_RGB32,qRgb(255,255,255));
  ink(wide,62,99,12,27);ink(wide,103,105,12,27);ink(wide,107,120,12,27);
  // S1: the neighbour's box where its ink starts, then 6 px early, in the gap
  // inside the match: both times the glyph at 103-105 is covered and 107 is not.
  QCOMPARE(right({{"abcd",QRect(60,10,40,20),90,0},{"next",QRect(107,10,20,20),90,0}},wide),105);
  QCOMPARE(right({{"abcd",QRect(60,10,40,20),90,0},{"next",QRect(101,10,20,20),90,0}},wide),105);
  // Round 3: a narrow last glyph (102-103) within a pixel of the neighbour's
  // box edge (103), after a narrower blank than the space behind it (104-108),
  // is the match's; the neighbour's ink at 109 stays.
  QImage narrow=page(QImage::Format_RGB32,qRgb(255,255,255));
  ink(narrow,62,99,12,27);ink(narrow,102,103,12,27);ink(narrow,109,120,12,27);
  QCOMPARE(right({{"abcd",QRect(60,10,40,20),90,0},{"next",QRect(103,10,20,20),90,0}},narrow),107);
  // S8: a picture cut off just past the neighbour's first ink still shows the space.
  QCOMPARE(right({{"abcd",QRect(60,10,40,20),90,0},{"next",QRect(107,10,20,20),90,0}},wide.copy(0,0,115,60)),105);
  // S6: a box that agrees with the picture is not crossed for an equally near
  // gap after the neighbour's first stroke (space 102-103, stroke 104, gap 105).
  QImage stroke=page(QImage::Format_RGB32,qRgb(255,255,255));
  ink(stroke,62,101,12,27);ink(stroke,104,104,12,27);ink(stroke,106,120,12,27);
  QCOMPARE(right({{"abcd",QRect(60,10,40,20),90,0},{"next",QRect(104,10,20,20),90,0}},stroke),102);
  // S2: matched ink below the neighbour's rows runs to 106, right up to the
  // neighbour's box; no blank column is left, so the whole margin stays.
  QImage low=page(QImage::Format_RGB32,qRgb(255,255,255));
  ink(low,62,99,12,17);ink(low,100,106,22,27);ink(low,107,126,10,17);
  QVERIFY(right({{"abcd",QRect(60,10,40,20),90,0},{"up",QRect(107,10,20,8),90,0}},low)>=106);
  // S5: ink filling most of the mark's rows is not taken for paper.
  QImage heavy=page(QImage::Format_RGB32,qRgb(255,255,255));
  ink(heavy,62,99,10,29);ink(heavy,99,101,5,34);ink(heavy,102,102,8,31);ink(heavy,104,114,8,31);
  QVERIFY(right({{"abcd",QRect(60,10,40,20),90,0},{"next",QRect(104,10,11,20),90,0}},heavy)>=102);
  // S3: opaque ink on a half-transparent white picture: what shows between the
  // words depends on the viewer, so the whole margin stays.
  QImage clear=page(QImage::Format_ARGB32,qRgba(255,255,255,128));
  ink(clear,62,99,12,27);ink(clear,107,120,12,27);
  QCOMPARE(right({{"abcd",QRect(60,10,40,20),90,0},{"next",QRect(107,10,20,20),90,0}},clear),99+15);
 }
 void marksCoverAClippedIpv4Digit() {
  QImage page(220,60,QImage::Format_RGB32);
  page.fill(QColor(32,33,36));
  QPainter painter(&page);
  const QColor ink(232,232,232);
  painter.fillRect(QRect(112,25,5,6),ink);
  painter.fillRect(QRect(118,23,4,8),ink);
  painter.fillRect(QRect(125,23,3,8),ink);
  painter.fillRect(QRect(132,23,5,8),ink);
  painter.fillRect(QRect(138,23,39,8),ink);
  painter.end();
  const auto left=[&](const QImage& image,const RecognizedWord& previous){
   const QList<RecognizedWord> row{previous,
                                   {"192.0.2.22",QRect(131,22,47,9),90,0}};
   return quickRedact::marks(row,{"ip",{1}},image.rect(),image).first().left();
  };
  for(int previousRight=126;previousRight<=128;++previousRight){
   const int start=left(page,{"at",QRect(112,23,previousRight-111,8),92,0});
   QVERIFY2(start>121&&start<=125,qPrintable(QString::number(start)));
  }
  QImage punctuation=page;
  QPainter edit(&punctuation);
  edit.fillRect(QRect(125,23,3,6),QColor(32,33,36));
  // Ink from other lines is in the padded scan but outside the matched row.
  edit.fillRect(QRect(125,19,3,3),ink);
  edit.fillRect(QRect(125,31,3,3),ink);
  edit.end();
  QCOMPARE(left(punctuation,{"at.",QRect(112,23,16,8),92,0}),129);
  QImage isolated=page;
  QPainter erase(&isolated);
  erase.fillRect(QRect(112,23,10,8),QColor(32,33,36));
  erase.end();
  QCOMPARE(left(isolated,{"I",QRect(125,23,3,8),92,0}),129);
 }
 void marksCoverAHoleInsideAKey() {
  const auto marks=[](const QList<QPair<int,int>>& ink,int second,const QList<RecognizedWord>& more={}){
   QImage image(1000,60,QImage::Format_RGB32);image.fill(Qt::white);
   {QPainter p(&image);for(const auto& [from,to]:ink)for(int x=from;x<to;x+=8)p.fillRect(QRect(x,22,6,16),Qt::black);}
   QList<RecognizedWord> row{{"vSWQ9iE8TxIu",QRect(0,20,96,20),90,0},{"GexnNwVvWWYK",QRect(second,20,96,20),90,0}};row+=more;
   return quickRedact::markBoxes(row,{"key",{0,1}},image.rect(),image).size();
  };
  QCOMPARE(marks({{0,272}},176),1);
  QCOMPARE(marks({{0,96},{176,272}},176),2);
  QCOMPARE(marks({{0,496}},400),2);
  // #3329: ten line heights are the taller word's, since Tesseract's boxes on one line differ in height.
  {QImage image(1000,60,QImage::Format_RGB32);image.fill(Qt::white);
   {QPainter p(&image);for(int x=0;x<300;x+=6)p.fillRect(QRect(x,24,5,9),Qt::black);}
   const QList<RecognizedWord> row{{"ciOiIUzlINilsInR5cCl6lkpX",QRect(0,24,64,9),15,0},{"VCJ9.",QRect(200,20,96,16),80,0}};
   QCOMPARE(quickRedact::markBoxes(row,{"key",{0,1}},image.rect(),image).size(),1);}
  QCOMPARE(marks({{0,272}},176,{{"note",QRect(120,20,32,20),90,0}}),2);
 }
 void webTokenPiecesAsMisread() {
  const auto at=[](const QString& text,int x,int width,int height=15){return RecognizedWord{text,QRect(x,20,width,height),30,0};};
  const auto texts=[](const QList<RecognizedWord>& row){QStringList words;for(const auto& word:row)words.append(word.text);return QStringList{"key: "+words.join(' ')};};
  const auto head=QString("ey")+"JhbGciOiJub251",second=QString("ey")+"JzdWliOiJzeW50aG";
  // A box far too narrow for its letters: the next piece stands where they end, not a column away.
  const QList<RecognizedWord> narrow{at(head,12,113),at("In0."+second,126,73),at("VOaWMtaW52Y",292,94,12),at("WxpZCJ9.",393,61),at("bm90LWEtc2InbmF0dXJI",454,157)};
  QCOMPARE(found(narrow,{"key"}),texts(narrow));
  // More misread characters than a word may have elsewhere.
  const QList<RecognizedWord> noisy{at(QString("ey")+"JhbGciOiJSUzl1NilsInRScCl",36,200),at("\u00e9lkpXVC)9.ey|zdW1i0i]",238,140),at("4QWN",380,30),at("In\u00ae@.",412,34),at("A8GI8vWwHtC391t2syo",448,150)};
  QCOMPARE(found(noisy,{"key"}),texts(noisy));
  // PaddleOCR reads a zero with a stroke as a theta, a character no token has.
  const auto theta=QString("ey")+"JhbGci0iJub25lIn\u03b8.ey"+"JzdwIi0iJzew50aGV\u03b8awMtZHlscWF0In\u03b8.SQuSTJSqGPNAHyljolFcCH";
  QCOMPARE(found({at(theta,14,610)},{"key"}),QStringList{"key: "+theta});
  const auto braced="{"+QString(theta).replace("ci0i","ciOi");QCOMPARE(found({at(braced,14,618)},{"key"}),QStringList{"key: "+braced});
  // Neon on #3468: also after words that hold an "eyl" or "ey" of their own, and past an equals sign.
  for(const auto& before:{QStringList{"they","logged","in."},QStringList{"they","left","the","staging","request","for","header="}}){
   QList<RecognizedWord> row;int x=14;for(const auto& word:before){row.append(at(word,x,int(word.size())*8));x+=int(word.size())*8+8;}
   row.append(at(theta,x,610));const auto read=found(row,{"key"});
   QVERIFY2(read.size()==1&&read.first().endsWith(theta),qPrintable(read.join('/')));
  }
  // A caret read into the start, before a hole in the second part; and a piece with misread characters after a narrow box.
  const QList<RecognizedWord> caret{at("l"+head+"In0."+second,12,260),at("VOaWMtaW52Y",340,94)},after{at(head,12,113),at("In0."+second,126,73),at("In\u00ae@Kx7]",292,60)};
  for(const auto& row:{caret,after})QCOMPARE(found(row,{"key"}),texts(row));
  // What stands a column away from the token stays readable, and so do words in brackets beside it.
  auto beside=narrow;beside.append(at("[copy]",620,45));beside.append(at("Rotated",760,55));
  QCOMPARE(found(beside,{"key"}),texts(narrow));
  // A word that only begins like a token doesn't draw anything in.
  QCOMPARE(found({at("eyJafjallajokull",12,113),at("(2010]",126,40),at("Kx7@Qp9]",300,60)},{"key"}),QStringList{});
 }
 void anUnderscoreAtTheSplit() {
  const QList<RecognizedWord> row{{"to",QRect(0,0,16,20),90,0},{"agnes",QRect(24,0,40,20),90,0},{"_moreau@harborpost.example",QRect(67,0,208,20),90,0}};
  QCOMPARE(found(row,QStringList{"email"}),QStringList{"email: agnes _moreau@harborpost.example"});
  const QList<RecognizedWord> ends{{"agnes_",QRect(24,0,48,20),90,0},{"moreau@harborpost.example",QRect(75,0,200,20),90,0}};
  QCOMPARE(found(ends,QStringList{"email"}),QStringList{"email: agnes_ moreau@harborpost.example"});
  // A word space away it is a word of its own.
  auto apart=row;apart.last().rect.translate(5,0);
  QVERIFY(!found(apart,QStringList{"email"}).join(' ').contains("agnes"));
  // A blank to fill in before an address.
  const QList<RecognizedWord> form{{"Email",QRect(0,0,40,20),90,0},{"___",QRect(43,0,24,20),90,0},{"agnes@harborpost.example",QRect(70,0,192,20),90,0}};
  QCOMPARE(found(form,QStringList{"email"}),QStringList{"email: agnes@harborpost.example"});
 }
 void aLoneSurrogateDoesNotStopAPattern() {
  QList<quickRedact::PatternOutcome> out;
  quickRedact::matchPatterns({QString(QChar(0xd800))+" JIRA-1"},{R"(JIRA-\d)"},[&](quickRedact::PatternOutcome outcome){out.append(outcome);});
  QCOMPARE(out.size(),1);QVERIFY(out.first().finished);QCOMPARE(out.first().hits,(QList<quickRedact::PatternHit>{{0,2,6}}));
 }
 void aPatternThatDoesNotCompileIsSkipped() {
  const auto candidates=words("JIRA-1 TICKET2");
  const auto result=quickRedact::find(candidates,{"list"},patterns({"(abc",R"(TICKET\d)"}));
  QCOMPARE(found(candidates,result),QStringList{"list: TICKET2"});QCOMPARE(result.skippedPatterns,QList<int>{0});
 }
 void noBudgetSkipsEveryPattern() {
  const auto candidates=words("Hammond filed JIRA-9");
  const auto result=quickRedact::find(candidates,{"list"},quickRedact::Sources{{},{},{"Hammond"},{R"(JIRA-\d)","x"}},0);
  QCOMPARE(found(candidates,result),QStringList{"list: Hammond"});
  QCOMPARE(result.skippedPatterns,(QList<int>{0,1}));
 }
 void smallTextCutIntoPieces() {
  const auto at=[](const QString& text,int x,int width){return RecognizedWord{text,QRect(x,60,width,14),100,0};};
  const QList<RecognizedWord> card{at("with",97,17),at("999",120,18),at("9998905176763",139,80),at("last",221,19)},apart{at("999",120,18),at("9998905176763",143,80)};
  QCOMPARE(found(card,QStringList{"card"}),QStringList{"card: 999 9998905176763"});
  // A space apart they stay two numbers.
  QCOMPARE(found(apart,QStringList{"card"}),QStringList{});
  const QList<RecognizedWord> email{at("write",78,25),at("to",104,12),at("jane.ro",118,38),at("e29",155,20),at("@mail.example.net",176,97),at("about",275,33)};
  QCOMPARE(found(email,QStringList{"email"}),QStringList{"email: jane.ro e29 @mail.example.net"});
  // #2921: small-type card splits have 2 px gaps (~0.12-0.20 of line height) or a short tight box next to a taller one,
  // and must be claimed as one card rather than half-covered as a phone.
  const auto box=[](const QString& text,int x,int width,int height){return RecognizedWord{text,QRect(x,60,width,height),100,0};};
  const QList<RecognizedWord> tightCard{box("with",97,24,12),box("9999993961",125,67,11),box("601945",194,41,11),box("last",238,20,12)};
  QCOMPARE(found(tightCard,QStringList{"card","phone"}),QStringList{"card: 9999993961 601945"});
  const QList<RecognizedWord> threePart{box("with",102,20,16),box("9999993961",126,68,16),box("601",195,17,16),box("945",214,20,16),box("last",238,20,16)};
  QCOMPARE(found(threePart,QStringList{"card","phone"}),QStringList{"card: 9999993961 601 945"});
  const QList<RecognizedWord> mixedHeight{box("37",562,12,8),box("2856928693378",575,77,15)};
  QCOMPARE(found(mixedHeight,QStringList{"card","phone"}),QStringList{"card: 37 2856928693378"});
  // A hyphenated card cut inside a group at <= 0.10*minH stays covered (#3240).
  const QList<RecognizedWord> dashedCut{at("4111-1111-11",10,80),at("11-1111",91,50)};
  QCOMPARE(found(dashedCut,QStringList{"card"}),QStringList{"card: 4111-1111-11 11-1111"});
  // Dashed timestamps, international phone numbers with '+', real-spaced IMEIs (0.25*h), and a freak tall box stay excluded.
  const QList<RecognizedWord> stamp{box("2026-06-23",10,70,16),box("23-28-20.png",82,80,16)};
  QCOMPARE(found(stamp,QStringList{"card"}),QStringList{});
  const QList<RecognizedWord> intlPhone{box("+86",10,24,16),box("13415148487",36,80,16)};
  QCOMPARE(found(intlPhone,QStringList{"card","phone"}),QStringList{"phone: +86 13415148487"});
  const QList<RecognizedWord> splitPlus{box("+",10,6,16),box("86",17,16,16),box("13415148487",35,80,16)};
  QCOMPARE(found(splitPlus,QStringList{"card"}),QStringList{});
  const QList<RecognizedWord> imei{box("49",25,14,16),box("762691",43,41,16),box("738504",86,43,16),box("1",131,6,16)};
  QCOMPARE(found(imei,QStringList{"card"}),QStringList{});
  const QList<RecognizedWord> tallBox{box("999",120,18,10),box("9998905176763",148,80,100)};
  QCOMPARE(found(tallBox,QStringList{"card"}),QStringList{});
 }
 void wrappedUrlTokenBeforeHost() {
  const auto pat=QStringLiteral("github")+QStringLiteral("_pat_")+QStringLiteral("11")+hexOf("pat3791a",20)+QLatin1Char('_')+base64Of("pat3791b",59).replace('+','A').replace('/','B');
  const auto head1=QStringLiteral("https://ci:")+pat.left(63);
  const auto tail1=pat.mid(63)+QStringLiteral("@github.com/northwind/payments.git");
  // 1. 30-char wrapped tail with (push) separate or glued by OCR: covered under both key-only and all.
  QCOMPARE(found(words("origin "+head1+" | "+tail1+" (push)"),QStringList{"key"}),QStringList{"key: "+head1+" "+tail1});
  QCOMPARE(found(words("origin "+head1+" | "+tail1+" (push)"),all),QStringList{"key: "+head1+" "+tail1});
  QCOMPARE(found(words("origin "+head1+" | "+tail1+"(push)"),all),QStringList{"key: "+head1+" "+tail1+"(push)"});
  // 2. 17-char wrapped tail with long repository path exceeding 1.5x token length if path were counted.
  const auto head2=QStringLiteral("https://bot:")+pat.left(76);
  const auto tail2=pat.mid(76)+QStringLiteral("@github.com/acme-labs-organization/very-long-billing-worker-repository.git(fetch)");
  QCOMPARE(found(words("origin "+head2+" | "+tail2),all),QStringList{"key: "+head2+" "+tail2});
  // 3. Short wrapped tail (5 chars) before @host/path.
  const auto head3=QStringLiteral("https://ci:")+pat.left(88);
  const auto tail3=pat.mid(88)+QStringLiteral("@github.com/acme/app.git");
  QCOMPARE(found(words("origin "+head3+" | "+tail3+" (push)"),QStringList{"key"}),QStringList{"key: "+head3+" "+tail3});
  // 4. Three-line wrap inside an open URL authority.
  const auto mid=pat.mid(45,30);
  const auto tail4=pat.mid(75)+QStringLiteral("@github.com/northwind/payments.git");
  QCOMPARE(found(words("origin https://ci:"+pat.left(45)+" | "+mid+" | "+tail4+" (fetch)"),QStringList{"key"}),
           QStringList{"key: https://ci:"+pat.left(45)+" "+mid+" "+tail4});
  // 5. Negative guards:
  // a) Wrapped repository path AFTER "@host" already closed the token stays visible.
  const auto ghp=QStringLiteral("gh")+QStringLiteral("p_")+hexOf("ghp3791",36);
  const auto closed=QStringLiteral("https://ci-runner:")+ghp+QStringLiteral("@gitlab.acme-labs.example/plat");
  QCOMPARE(found(words("upstream "+closed+" | form/billing-worker.git (fetch)"),all),QStringList{"key: "+closed});
  // b) Wrap right before "@github.com" has no secret tail on line 2.
  QCOMPARE(found(words("origin https://ci:"+pat+" | @github.com/northwind/payments.git"),QStringList{"key"}),QStringList{"key: https://ci:"+pat});
  // c) Shell prompt on the next line stays visible.
  QCOMPARE(found(words("origin "+head1+" | patrick@nixos66:~/src/payments$ ls"),QStringList{"key"}),QStringList{"key: "+head1});
  // d) Unrelated lowercase email address on the next line is not swallowed into the key match.
  QCOMPARE(found(words("origin "+head1+" | alice.smith@example.com"),QStringList{"key"}),QStringList{"key: "+head1});
  // e) Separate prefixed token on the next line stays its own match.
  const auto ghp2=QStringLiteral("gh")+QStringLiteral("p_")+hexOf("ghp3791b",36);
  QCOMPARE(found(words("origin "+head1+" | "+ghp2+"@github.com/a/b.git"),QStringList{"key"}),
           (QStringList{"key: "+head1,"key: "+ghp2+"@github.com/a/b.git"}));
 }
 void wrappedWebhookUrls() {
  const auto slackSecret=base64Of("slack3776",24).replace('+','A').replace('/','B');
  const auto slackBase=QStringLiteral("https://hooks.slack.com/services/T04ABCD12/B05EFGH34/");
  // 1. Slack webhook wrapped after second path segment, followed by ordinary prose on line 3.
  QCOMPARE(found(words(slackBase+" | "+slackSecret+" | Send alerts to ops"),QStringList{"key"}),
           QStringList{"key: "+slackBase+" "+slackSecret});
  QCOMPARE(found(words(slackBase+" | "+slackSecret+" | Send alerts to ops"),all),
           QStringList{"key: "+slackBase+" "+slackSecret});
  // 2. Slack webhook wrapped inside a quoted .env assignment.
  QCOMPARE(found(words("SLACK_WEBHOOK=\""+slackBase+" | "+slackSecret+"\" | APP_ENV=production"),QStringList{"key"}),
           QStringList{"key: SLACK_WEBHOOK=\""+slackBase+" "+slackSecret+"\""});
  // 3. Slack webhook wrapped inside the path before B05EFGH34.
  QCOMPARE(found(words("https://hooks.slack.com/services/T04ABCD12/ | B05EFGH34/"+slackSecret),QStringList{"key"}),
           QStringList{"key: https://hooks.slack.com/services/T04ABCD12/ B05EFGH34/"+slackSecret});
  // 4. Discord webhook wrapped across 3 lines with a short mixed-case tail (no digits) on line 3.
  const auto dMid=base64Of("disc3776",44).replace('+','C').replace('/','D');
  const auto dHead=QStringLiteral("https://discord.com/api/webhooks/1234567890123456789/xYz");
  QCOMPARE(found(words(dHead+" | "+dMid+" | KlMnOpQr | Save webhook"),QStringList{"key"}),
           QStringList{"key: "+dHead+" "+dMid+" KlMnOpQr"});
  // 5. Discord webhook already long enough on line 1 still covers its wrapped tail on line 2.
  const auto dHeadLong=QStringLiteral("https://discord.com/api/webhooks/1234567890123456789/")+dMid.left(16);
  QCOMPARE(found(words(dHeadLong+" | "+dMid.mid(16)+" | Done"),QStringList{"key"}),
           QStringList{"key: "+dHeadLong+" "+dMid.mid(16)});
  // 6. Wrapped Slack webhook inside a main column beside a left navigation sidebar.
  const QList<RecognizedWord> withSidebar{
   {"Webhooks",QRect(20,20,72,16),95,0},
   {slackBase,QRect(240,20,420,16),95,0},
   {"Settings",QRect(20,44,68,16),95,1},
   {slackSecret,QRect(240,44,192,16),95,1},
   {"Billing",QRect(20,68,56,16),95,2},
   {"Overview",QRect(240,68,72,16),95,2},
  };
  QCOMPARE(found(withSidebar,all),QStringList{"key: "+slackBase+" "+slackSecret});
  // 6b. Tesseract-split webhook line and middle line (0.8-1.0 glyph gaps inside URL/token pieces).
  const QList<RecognizedWord> tessSplit{
   {"https://discord.",QRect(170,80,128,14),90,0},
   {"com/api/webhooks",QRect(306,80,128,14),90,0},
   {"/1234567890123456789/xYz",QRect(441,80,192,14),90,0},
   {dMid.left(20),QRect(170,102,160,14),90,1},
   {dMid.mid(20),QRect(337,102,192,14),90,1},
   {"KlMnOpQr",QRect(170,124,64,14),90,2},
   {"Save",QRect(170,146,32,14),90,3},
  };
  QCOMPARE(found(tessSplit,QStringList{"key"}),
           QStringList{"key: https://discord. com/api/webhooks /1234567890123456789/xYz "+dMid.left(20)+" "+dMid.mid(20)+" KlMnOpQr"});
  // 6c. Wrapped right after bare host (Discord, Teams) and wrapped after query "&" (Azure Logic).
  QCOMPARE(found(words("https://discord.com/ | api/webhooks/1234567890123456789/"+dMid.left(20)),QStringList{"key"}),
           QStringList{"key: https://discord.com/ api/webhooks/1234567890123456789/"+dMid.left(20)});
  const auto teamsTail=QStringLiteral("webhookb2/")+hexOf("teams3776a",8)+"-1111-2222-3333-"+hexOf("teams3776b",12)+"@"+hexOf("teams3776c",8);
  QCOMPARE(found(words("https://webhook.office.com/ | "+teamsTail),QStringList{"key"}),
           QStringList{"key: https://webhook.office.com/ "+teamsTail});
  const auto azSig=base64Of("az3776",24).replace('+','A').replace('/','B');
  QCOMPARE(found(words("https://logic.azure.com/workflows/abc/triggers/manual/paths/invoke?sp=%2Ftriggers& | sv=1.0&sig="+azSig),QStringList{"key"}),
           QStringList{"key: https://logic.azure.com/workflows/abc/triggers/manual/paths/invoke?sp=%2Ftriggers& sv=1.0&sig="+azSig});
  // 7. Negative guards: masked webhook, incomplete host + prose, and prose after slash stay visible.
  QCOMPARE(found(words("https://hooks.slack.com/services/T00000000/B00000000/ | "+QString(24,'X')),QStringList{"key"}),QStringList{});
  QCOMPARE(found(words("https://hooks.slack.com/ | Click here for docs"),QStringList{"key"}),QStringList{});
  QCOMPARE(found(words(slackBase+" | documentation"),QStringList{"key"}),QStringList{});
  // 8. Complete webhook on line 1 does not swallow ordinary text or a new URL on line 2.
  QCOMPARE(found(words(slackBase+slackSecret+" | Click Save"),QStringList{"key"}),QStringList{"key: "+slackBase+slackSecret});
 }
 void multiColumnWrappedSecrets() {
  // #3784: hyphen-wrapped email in left column with right column at the same height.
  const QList<RecognizedWord> twoColEmail{
   {"Kontakt:",QRect(20,20,64,16),95,0},
   {"lukas.weber@feldstein-",QRect(92,20,176,16),95,0},
   {"IBAN",QRect(480,20,32,16),95,0},
   {"Nordbank",QRect(520,20,64,16),95,0},
   {"gmbh.example",QRect(20,44,96,16),95,1},
   {"BIC",QRect(480,44,24,16),95,1},
   {"COBADEFF",QRect(512,44,64,16),95,1},
  };
  QCOMPARE(found(twoColEmail,QStringList{"email"}),QStringList{"email: lukas.weber@feldstein- gmbh.example"});
  QCOMPARE(found(twoColEmail,all),QStringList{"email: lukas.weber@feldstein- gmbh.example"});
  // #3785: webmail inbox wrapped 16-digit card (4532 7589 1204 / 8818) with date column beside it.
  const QList<RecognizedWord> inboxCard{
   {"Card",QRect(20,20,32,16),95,0},
   {"4532",QRect(60,20,32,16),95,0},
   {"7589",QRect(100,20,32,16),95,0},
   {"1204",QRect(140,20,32,16),95,0},
   {"Yesterday",QRect(540,20,72,16),95,0},
   {"8818",QRect(20,44,32,16),95,1},
   {"confirmed",QRect(60,44,72,16),95,1},
   {"Inbox",QRect(540,44,40,16),95,1},
  };
  QCOMPARE(found(inboxCard,QStringList{"card"}),QStringList{"card: 4532 7589 1204 8818"});
  QCOMPARE(found(inboxCard,all),QStringList{"card: 4532 7589 1204 8818"});
  // #3785: wrapped international phone (+1 202 555 / 0148) and area-code phone ((415) / 555-0192).
  const QList<RecognizedWord> inboxPhones{
   {"Call",QRect(20,20,32,16),95,0},
   {"+1",QRect(60,20,16,16),95,0},
   {"202",QRect(84,20,24,16),95,0},
   {"555",QRect(116,20,24,16),95,0},
   {"Dec",QRect(520,20,24,16),95,0},
   {"22",QRect(552,20,16,16),95,0},
   {"0148",QRect(20,44,32,16),95,1},
   {"urgent",QRect(60,44,48,16),95,1},
   {"Starred",QRect(520,44,56,16),95,1},
   {"Office",QRect(20,110,48,16),95,2},
   {"(415)",QRect(76,110,40,16),95,2},
   {"10:42",QRect(520,110,40,16),95,2},
   {"AM",QRect(568,110,16,16),95,2},
   {"555-0192",QRect(20,134,64,16),95,3},
   {"desk",QRect(92,134,32,16),95,3},
   {"Read",QRect(520,134,32,16),95,3},
  };
  QCOMPARE(found(inboxPhones,all),(QStringList{"phone: +1 202 555 0148","phone: (415) 555-0192"}));
 }
 void hyphenWrappedLabelledPasswords() {
  // 1. Exact cases from #3789: French and English hyphen-wrapped passwords.
  QCOMPARE(found(words("Mot de passe : Lumiere- | Lyon2026!"),QStringList{"key"}),
           QStringList{"key: Lumiere- Lyon2026!"});
  QCOMPARE(found(words("Mot de passe : Soleil- | Marseille2026!"),all),
           QStringList{"key: Soleil- Marseille2026!"});
  QCOMPARE(found(words("Password: Harbor- | Bridge2026!"),QStringList{"key"}),
           QStringList{"key: Harbor- Bridge2026!"});
  // 2. Multi-column booking card with Tesseract-style tight ink boxes (16 px above 24-25 px descender box).
  const QList<RecognizedWord> twoColCard{
   {"Mot",QRect(20,20,24,15),95,0},
   {"de",QRect(52,20,16,15),95,0},
   {"passe",QRect(76,22,40,15),95,0},
   {":",QRect(124,20,8,15),95,0},
   {"Lumiere-",QRect(140,20,64,16),95,0},
   {"Chambre",QRect(420,20,56,16),95,0},
   {"412",QRect(484,20,24,16),95,0},
   {"Lyon2026!",QRect(20,48,72,24),95,1},
   {"Check-out",QRect(420,48,72,16),95,1},
   {"11:00",QRect(500,48,40,16),95,1},
  };
  QCOMPARE(found(twoColCard,all),QStringList{"key: Lumiere- Lyon2026!"});
  // 3. Three-line hyphen wrap, short prefix, and word-plus-year password (S2).
  QCOMPARE(found(words("Password: Harbor- | Lyon- | 2026!"),QStringList{"key"}),
           QStringList{"key: Harbor- Lyon- 2026!"});
  QCOMPARE(found(words("Password: Go- | Bridge2026!"),QStringList{"key"}),
           QStringList{"key: Go- Bridge2026!"});
  QCOMPARE(found(words("Password: Winter- | 2026"),QStringList{"key"}),
           QStringList{"key: Winter- 2026"});
  // 4. Trailing parenthetical note on line 2 stays visible while the strong password half is covered.
  QCOMPARE(found(words("Mot de passe : Lumiere- | Lyon2026! (temporaire)"),QStringList{"key"}),
           QStringList{"key: Lumiere- Lyon2026!"});
  // 5. Column isolation (S3): right-column password ignores left-column strong word, and a password
  // with nothing under it does not pull a strong word from the right column.
  const QList<RecognizedWord> rightColCard{
   {"Notes",QRect(20,20,40,16),95,0},
   {"Password:",QRect(420,20,72,16),95,0},
   {"Harbor-",QRect(500,20,56,16),95,0},
   {"Lyon2026!",QRect(20,44,72,16),95,1},
   {"Bridge2026!",QRect(420,44,88,16),95,1},
  };
  QCOMPARE(found(rightColCard,QStringList{"key"}),QStringList{"key: Harbor- Bridge2026!"});
  const QList<RecognizedWord> emptyBelowCard{
   {"Mot",QRect(20,20,24,16),95,0},
   {"de",QRect(52,20,16,16),95,0},
   {"passe",QRect(76,20,40,16),95,0},
   {":",QRect(124,20,8,16),95,0},
   {"Lumiere-",QRect(140,20,64,16),95,0},
   {"Details",QRect(420,20,56,16),95,0},
   {"Marseille2026!",QRect(420,44,112,16),95,1},
  };
  QCOMPARE(found(emptyBelowCard,QStringList{"key"}),QStringList{"key: Lumiere-"});
  // 6. Negative guards:
  // a) Prose wrapped at a hyphen ("Password: auto- / generated on first login") does not pull line 2.
  QCOMPARE(found(words("Password: auto- | generated on first login"),QStringList{"key"}),
           QStringList{"key: auto-"});
  // b) Next field's label (spaced or single-word chunk like PIN), ISO date, and masked tail stay uncovered.
  QCOMPARE(found(words("Password: Harbor- | Username: alice"),QStringList{"key"}),
           QStringList{"key: Harbor-"});
  const QList<RecognizedWord> formNextLabel{
   {"Password:",QRect(20,20,72,16),95,0},
   {"Harbor-",QRect(200,20,56,16),95,0},
   {"PIN",QRect(20,44,24,16),95,1},
   {"4821",QRect(200,44,32,16),95,1},
  };
  QCOMPARE(found(formNextLabel,QStringList{"key"}),
           (QStringList{"key: Harbor-","key: 4821"}));
  QCOMPARE(found(words("Password: Harbor- | 2026-12-24"),QStringList{"key"}),
           QStringList{"key: Harbor-"});
  QCOMPARE(found(words("Password: Harbor- | 2026."),QStringList{"key"}),
           QStringList{"key: Harbor-"});
  QCOMPARE(found(words("Password: Harbor- | ****"),QStringList{"key"}),
           QStringList{"key: Harbor-"});
 }
 void builtInKindsIgnoreTheSources() {
  const auto candidates=words("Write to jane.doe@example.co.uk or call +44 20 7946 0958 | Patrick Hudson");
  const auto result=quickRedact::find(candidates,all,quickRedact::Sources{"phudson","Patrick Hudson",{"Patrick Hudson"},{"Patrick"}});
  QCOMPARE(result.matches,quickRedact::find(candidates,all));
 }
 void ibanNumbers() {
  // German (grouped, compact, and Luhn-overlapping trailing digits covered from DE44 to 31).
  QCOMPARE(found(words("IBAN: DE89 3704 0044 0532 0130 00"),all),QStringList{"card: DE89 3704 0044 0532 0130 00"});
  QCOMPARE(found(words("IBAN: DE89370400440532013000"),all),QStringList{"card: DE89370400440532013000"});
  QCOMPARE(found(words("Konto DE44 5001 0517 5407 3249 31."),all),QStringList{"card: DE44 5001 0517 5407 3249 31."});
  QCOMPARE(found(words("Account GB29 NWBK 6016 1331 9268 19"),all),QStringList{"card: GB29 NWBK 6016 1331 9268 19"});
  QCOMPARE(found(words("DE89 3704 0044 ~~~~ Paid | 0532 0130 00 ~~~~ EUR"),all),QStringList{"card: DE89 3704 0044 0532 0130 00"});
  // OCR slips (O/0, I/1, l/1) accepted only when mod-97 proves it.
  QCOMPARE(found(words("DE89 37O4 OO44 0532 0I30 00"),all),QStringList{"card: DE89 37O4 OO44 0532 0I30 00"});
  QCOMPARE(found(words("GB29 NWBK 6O16 l331 9268 I9"),all),QStringList{"card: GB29 NWBK 6O16 l331 9268 I9"});
  QCOMPARE(found(words("DE88 37O4 OO44 0532 0I30 00"),all),QStringList{});
 }
 void meetingLinkPasscodes() {
  const QString p1=QString("R7k2")+"mPq9"+"xWn4";
  const QString zoom="https://meet.northwind.example/j/84920173645?pwd="+p1;
  const QList<RecognizedWord> oneLine{{zoom,QRect(20,40,488,16),95,0}};
  const auto mZoom=quickRedact::find(oneLine,all);
  QCOMPARE(found(oneLine,all),QStringList{"key: "+zoom});
  QCOMPARE(mZoom.size(),1);
  const auto zoomBoxes=quickRedact::markBoxes(oneLine,mZoom.first(),QRect(0,0,700,120));
  QCOMPARE(zoomBoxes.size(),1);
  // The host and meeting path (first ~360 px) remain uncovered; the passcode at the right end is covered.
  QVERIFY(zoomBoxes.first().mark.left()>300);
  QVERIFY(zoomBoxes.first().mark.right()>=oneLine.first().rect.right());
  // Two password parameters in one URL produce two separate marks.
  const QString twoUrl="https://meet.northwind.example/j/84920173645?pwd="+p1+"&passcode=482913";
  const QList<RecognizedWord> twoOne{{twoUrl,QRect(20,40,616,16),95,0}};
  const auto mTwo=quickRedact::find(twoOne,QStringList{"key"});
  QCOMPARE(mTwo.size(),1);
  QCOMPARE(quickRedact::markBoxes(twoOne,mTwo.first(),QRect(0,0,800,120)).size(),2);
 }
 void labelledLicenseKeys() {
  const QString k1=QStringList{"ACME","9R4T2","7W5K8","3M6N1","8P2V5"}.join('-');
  for(const QStringList& cats:{QStringList{"key"},all}){
   QCOMPARE(found(words("Product License Key: "+k1),cats),QStringList{"key: "+k1});
   QCOMPARE(found(words("Section 4. License Key: You are granted a non-exclusive license to use this software."),cats),QStringList{});
   QCOMPARE(found(words("License key: your-license-key-here | Product key: sample-product-key"),cats),QStringList{});
  }
 }
};
QTEST_APPLESS_MAIN(QuickRedactTest)
#include "test_quick_redact.moc"
