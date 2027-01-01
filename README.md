# Playden Trophies — نظام التروفيز لألعاب Playden على PS5 (FW 14.23)

أداة تروفيز أصلية مكتوبة بلغة **Pure C11** بالكامل ومصمّمة حصراً لألعاب الـ PC التي تعمل داخل **Playden (`gbe_fork`)** على أجهزة **PS5 Slim / PS5 المهكّرة بنظام 14.23** (عبر `elfldr` / **PS5 Payload Manager** على المنفذ `9021`).

توفّر الأداة نفس تجربة تروفيز PS5 الأصلية ببساطة تامة، **دون أي لمس أو تعديل لملفات تروفيز سوني (`/user/trophy2/` أو `/user/trophy/`) ودون أي حقن لـ `SceShellUI`**.

---

## المزايا الأساسية

1. **قراءة أسماء وأغلفة ألعاب Playden تلقائياً (بدون إنترنت) + أرشيف دائم (`/data/playden-trophies/`)**:
   - يقرأ أسماء الألعاب وأغلفتها تلقائياً من `/data/playden/runtime-state/installs.json` (وبقية JSON في `runtime-state/` و`user/`)، وبطاقات `/data/homebrew/FAKE78*/sce_sys/` (`param.json` و`icon0.png`/`pic0.png`)، ومجلد `/data/playden/art/` (`.jpg`/`.png`/`.webp`).
   - يحفظ قاعدة بيانات SQLite آمنة ضد انقطاع الطاقة (`PRAGMA journal_mode=TRUNCATE`، `PRAGMA synchronous=FULL`، `PRAGMA foreign_keys=ON`) ولا يكتب فوق الأسماء الحقيقية برقم AppID.
   - ينسخ غلاف اللعبة، جميع أيقونات التروفيز المفتوحة والمقفلة، ملف `schema.json`، وجميع اللقطات ومقاطع الفيديو بشكل دائم؛ إذا حذفت اللعبة من Playden تبقى بكل تروفياتها وصورها ومقاطعها بحالة `مؤرشفة (archived)`.
   - حساب تلقائي للدرجة من نسبة الندرة (أقل من 15% ذهبي، 15–45% فضي، غير ذلك برونزي)، ومنح تلقائي لـ **التروفي البلاتيني** عند إكمال 100%، وحساب **مستوى التروفيز (1–999)** بنظام نقاط سوني (برونزي 15، فضي 30، ذهبي 90، بلاتيني 300).
2. **تفعيل وجلب تروفيز `gbe_fork` بطريقتين مع حماية صلاحيات Playden**:
   - شارة واضحة في صفحة كل لعبة: **`جاهزة للرصد`** أو **`تحتاج جلب قائمة التروفيز`**.
   - **الطريقة أ (تلقائية عبر Steam Web API):** إدخال مفتاح Steam Web API اختيارياً في الإعدادات، والضغط على **«جلب التروفيز من Steam»** (`POST /api/games/<app_id>/fetch-schema`) عبر `libSceHttp2`/`libSceSsl` المحمّلة ديناميكياً وقت التشغيل (صفر إضافات على `DT_NEEDED`) لجلب الأسماء والأوصاف بالعربية مع بديل إنجليزي، ونسب الندرة الحقيقية، والأيقونات، وتوليد `steam_settings/achievements.json`.
   - **الطريقة ب (يدوية بدون مفتاح API — من الجوال):** رفع ملف `achievements.json` أو أرشيف `steam_settings.zip` (`POST /api/games/<app_id>/import-schema`) مع حماية Zip Slip وأرشفة الأيقونات تلقائياً.
   - **حماية ملكية Playden:** قبل أي كتابة داخل `steam_settings/` يُؤخذ نسخ احتياطي في `.ptv-backup/`، وتُحفظ الملكية الأصلية (`lstat` ← `chown`) بصلاحيات آمنة (`0644` للملفات و`0755` للمجلدات، وممنوع `chmod 0777`).
3. **إشعار PS5 الأصلي + صوت التروفي داخل اللعبة**:
   - إشعار نظام PS5 فوري عبر `sceKernelSendNotificationRequest` مع دعم كامل لأسماء التروفيز العربية والإنجليزية (UTF-8)، مع إثبات إقلاع فوري (`/data/playden-trophies/boot_ok.txt` وإشعار `PTV: main() started`).
   - زر اختياري في الإعدادات لتثبيت صوت التروفي (`trophy.wav`) داخل مسار `gbe_fork` (`steam_settings/sounds/overlay_achievement_notification.wav`) بعد أخذ نسخة احتياطية `.bak` تلقائياً.
4. **تصوير لحظة فتح التروفي بالهاردوير (`libSceAvcap2.sprx` — متوافق مع FW 14.23، متوقف افتراضياً)**:
   - تحميل ديناميكي بالترتيب الإلزامي: `libSceIpmi.sprx` ← `libSceAvcap2.sprx` ← `libSceResourceArbitrator.sprx` (بروفايل `180` عبر NIDs المؤكدة).
   - دعم كامل لبنية `sceAvcap2OpenVideo` على FW ≥ 13.40 (شاملاً **14.23**: حجم `0x2e8` بإزاحة `+8` مع fallback تلقائي إلى `0x2e0`) وحسابات معدل البت 64-bit (`uint64_t`) لمنع خطأ `0x80c78000`.
   - مخزن دائري H.264 (~16 MB) يلتقط آخر 10 أو 15 ثانية (مع تأخير ~1.5 ثانية لظهور إشعار PS5 داخل المقطع) ويدمجه مباشرة في `.mp4` قياسي عبر `minimp4.h` بسرعة تشغيل حقيقية `1x` (90 kHz) وكتابة ذرية (`.tmp` ← `fsync` ← `rename`).
   - أوضاع سوني المطابقة: **إيقاف (افتراضي)** | **فيديو 15 ثانية + لقطة** | **فيديو 10 ثوانٍ + لقطة** | **لقطة فقط** | **فيديو للذهبي والبلاتيني فقط**.
5. **واجهة عربية RTL مطابقة لتروفيز PS5 + رمز QR للجوال**:
   - واجهة ويب مدمجة بالكامل داخل ملف `playden-trophies.elf` واحد على المنفذ **`8190`** بدون أي رابط خارجي (تعمل 100% خلف `nanoDNS`) مع دعم **HTTP Range 206** لتشغيل مقاطع MP4، و**WebSocket** للتحديث الفوري، و**مولّد QR محلي**، و**نسخ احتياطي واستعادة ZIP بدون استهلاك الرام (Zero-OOM)**.

---

## خطوات التثبيت عبر PS5 Payload Manager

1. افتح تطبيق **PS5 Payload Manager** على جهازك.
2. انتقل إلى **Settings** ← **Manage Sources** ← **Add Source**.
3. الصق رابط ملف `repo.json` المباشر من مستودعك على GitHub:
   ```text
   https://raw.githubusercontent.com/wibsites/playden-trophies/main/repo.json
   ```
4. ثبّت حمولة **`playden-trophies.elf`** وشغّلها (يُفضّل تفعيل **Auto-Load** لتعمل تلقائياً مع كل تشغيل للتهكير).
5. سيظهر إشعار **`PTV: main() started`** يليه إشعار بعنوان الشبكة المحلية، مثل:
   ```text
   Playden Trophies يعمل على http://192.168.1.50:8190
   ```
6. افتح العنوان `http://<PS5_IP>:8190` من متصفح الـ PS5 أو الجوال عبر رمز **QR**.

> **ملاحظة:** يمكنك تشغيل الحمولة مباشرة أيضاً بإرسال `playden-trophies.elf` إلى `elfldr` على المنفذ `9021`. عند إعادة تشغيل الحمولة تقوم تلقائياً بإيقاف النسخة السابقة بنظافة عبر `app.pid` (`SIGTERM` ثم انتظار حتى 3 ثوانٍ قبل `SIGKILL`).

---

## هيكل الحفظ الدائم على PS5

```text
/data/playden-trophies/
├── boot_ok.txt                 # إثبات إقلاع فوري من أول سطر في main()
├── trophies.db                 # قاعدة SQLite الدائمة (TRUNCATE + FULL)
├── config.json                 # إعدادات التصوير ومفتاح Steam الاختياري ومسارات البحث
├── app.log                     # سجل تشخيصي دوّار بحد أقصى 2MB
├── app.pid                     # معرّف العملية للاستبدال النظيف
├── sounds/trophy.wav           # صوت التروفي (يمكن استبداله)
└── games/<app_id>/
    ├── cover.png / .jpg / .webp # الغلاف المحفوظ تلقائياً من Playden
    ├── icons/                  # جميع أيقونات التروفيز المفتوحة والمقفلة
    ├── schema.json             # نسخة دائمة من التروفيز
    └── captures/               # مقاطع ولقطات لحظة فتح التروفي
        ├── <api_name>.mp4
        └── <api_name>.jpg
```

---

## ملاحظة وضع 120Hz

إذا كان خيار **120Hz Output** مفعّلاً في إعدادات شاشة الـ PS5 ورفض مشفّر `libSceAvcap2` فتح جلسة التصوير أثناء لعبة تعمل بـ 120Hz (أو كان بروفايل `180` محجوزاً من أداة أخرى مثل Remote Play)، فلن تتوقف الأداة أبداً:
- يظهر السبب مباشرة في صفحة **الإعدادات ← حالة التصوير** وفي `app.log`.
- يستمر تسجيل التروفيز وإرسال الإشعارات وحفظ الأرشيف بشكل طبيعي 100%.

---

## البناء والاختبارات التلقائية (GitHub Actions)

لا حاجة لأي كمبيوتر محلي؛ كل البناء والاختبارات يتم آلياً عبر [`.github/workflows/build.yml`](.github/workflows/build.yml):
1. يستنسخ ويبني أحدث commit من `ps5-payload-dev/sdk` باستخدام **`clang-18` و`lld-18` صراحةً** (Pure C بدون `libcxx`) مع تفعيل `actions/cache@v4`.
2. يولّد `assets/trophy.wav` وأيقونة `512×512` (`assets/icon0.png`) ويدمج `web/` والأصول داخل `src/embedded_assets.c`.
3. يشغّل جميع اختبارات الوحدة على Linux (`make test` تحت `-std=c11 -Wall -Wextra -Werror`):
   - `tests/test_db_scanner_watcher.c`: حلقات روابط Wine (`dosdevices/z:`), صيغ `gbe_fork` العربية/الإنجليزية، قراءة أسماء وأغلفة Playden (`installs.json`, `art/`, `FAKE78*/sce_sys/`), الأرشفة وحذف اللعبة، منع التكرار، البلاتيني ومستوى سوني، وتعدد الخيوط.
   - `tests/test_minimp4.c`: بنية FW 14.23 (`0x2e8` + 64-bit)، التفاف الـ Ring Buffer وحقن SPS/PPS، فحص حقيقي لملف MP4 عبر `MP4D_open`، وطابور التروفي + البلاتيني المتزامن.
   - `tests/test_http_backup.c`: طلبات HTTP Range (`206`/`416`/`HEAD`)، صد Path Traversal وZip Slip، استيراد JSON وZIP وجلب Steam Web API (مع التحقق من `.ptv-backup/` وصلاحيات `0644` وتحديث `0/0` إلى العدد الحقيقي)، ودورة النسخ الاحتياطي والاستعادة.
   - `playden-trophies-host --selftest`: فحص الكتابة وسلامة SQLite.
4. يصرف `playden-trophies.elf` و`playden-trophies-debug.elf` عبر `prospero-clang` (`clang-18`/`lld-18`)، ويفشل البناء تلقائياً إذا غابت `clang version 18.` من `.comment` أو قلّ حجم `__kernel_init` عن `3800` بايت أو تسربت أي مكتبة اختيارية إلى `DT_NEEDED`.
5. عند إنشاء Tag/Release (`v*`) يرفع `playden-trophies.elf` و`playden-trophies-debug.elf` ويحدّث `repo.json` تلقائياً بالبصمة **SHA-256**.
