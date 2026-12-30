#pragma once
#include <QByteArray>
#include <QByteArrayView>
namespace putgd {
// Qt's PNG quality for screenshots put.gd encodes itself: 80 is zlib level 1. On 1080p desktop captures
// it encoded 1.4 to 4.3 times faster than Qt's default (level 6) on m74, and files came out between 28%
// smaller and 23% larger; at about 1 MiB/s upload the time saved roughly equals the extra bytes' time,
// and on any faster link it is a net saving.
inline constexpr int capturePngQuality=80;
// A hint comes from the actual encoded signature, never a claimed MIME type.
// Other bytes retain Qt's existing content detection, including mislabeled data.
inline QByteArray imageFormatHint(QByteArrayView bytes) {
 static constexpr char pngSignature[]="\x89PNG\r\n\x1a\n";
 return bytes.startsWith(QByteArrayView(pngSignature,8))?QByteArray("png"):QByteArray{};
}
// Magic-byte format hint for isolated codec workers (putgd-ui --image-job) so
// QImageReader opens the matching plugin directly instead of probing every
// installed plugin. Callers must still fall back to full content detection if
// the hinted reader fails (for example on a mislabeled or truncated header).
inline QByteArray magicImageFormatHint(QByteArrayView bytes) {
 static constexpr char pngSignature[]="\x89PNG\r\n\x1a\n";
 static constexpr char jpegSignature[]="\xff\xd8\xff";
 static constexpr char gif87Signature[]="GIF87a";
 static constexpr char gif89Signature[]="GIF89a";
 if(bytes.startsWith(QByteArrayView(pngSignature,8)))return QByteArray("png");
 if(bytes.startsWith(QByteArrayView(jpegSignature,3)))return QByteArray("jpeg");
 if(bytes.size()>=12&&bytes.first(4)=="RIFF"&&bytes.sliced(8,4)=="WEBP")return QByteArray("webp");
 if(bytes.startsWith(QByteArrayView(gif87Signature,6))||bytes.startsWith(QByteArrayView(gif89Signature,6)))return QByteArray("gif");
 if(bytes.size()>=2&&bytes[0]=='B'&&bytes[1]=='M')return QByteArray("bmp");
 return {};
}
}
