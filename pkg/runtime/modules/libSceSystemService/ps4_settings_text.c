
// SPDX-License-Identifier: GPL-2.0-or-later
#include "ps4_settings_text.h"
#include "ps4_language.h"

static const char *const kEn[ST_COUNT] = {
    "Settings",
    "To open this window again, hold Option at launch or press ⌘, in the game.",
    "Game language:", "PS4 Pro mode", "MetalFX upscaling to the window size", "FPS counter", "Controller vibration", "Remember",
    "OK", "Cancel",
    "The game keeps running. Language and PS4 Pro mode need a restart and only change if “Remember” is on.",
    "Restart required",
    "The language or PS4 Pro mode changes after a restart. Unsaved progress will be lost.",
    "Restart Now", "Later", "The settings could not be saved.", "The game could not be restarted.",
    "Settings…", "Quit *%*@", "Close Window", "Graphics Backend", "Metal3", "Metal4"
};

static const char *const kJa[ST_COUNT] = {
    "設定",
    "もう一度開くには、起動時にOptionキーを押したままにするか、ゲーム中に⌘,を押してください。",
    "ゲームの言語:", "PS4 Proモード", "MetalFXでウインドウサイズにアップスケール", "FPS表示", "コントローラーの振動", "設定を記憶",
    "OK", "キャンセル",
    "ゲームは動作し続けます。言語とPS4 Proモードは「設定を記憶」がオンの場合のみ、再起動後に変更されます。",
    "再起動が必要です",
    "言語またはPS4 Proモードは再起動後に変更されます。保存していない進行状況は失われます。",
    "今すぐ再起動", "あとで", "設定を保存できませんでした。", "ゲームを再起動できませんでした。",
    "設定…", "*%*@を終了", "ウインドウを閉じる",
    "Metal グラフィックスバックエンド", "Metal3", "Metal4"
};

static const char *const kFr[ST_COUNT] = {
    "Réglages",
    "Pour rouvrir cette fenêtre, maintenez Option au lancement ou appuyez sur ⌘, dans le jeu.",
    "Langue du jeu :", "Mode PS4 Pro", "Mise à l’échelle MetalFX à la taille de la fenêtre", "Compteur d’IPS", "Vibrations de la manette",
    "Mémoriser", "OK", "Annuler",
    ("Le jeu continue. La langue et le mode PS4 Pro nécessitent un redémarrage et ne changent que si "
     "« Mémoriser » est activé."),
    "Redémarrage requis",
    "La langue ou le mode PS4 Pro changera après un redémarrage. La progression non sauvegardée sera perdue.",
    "Redémarrer", "Plus tard", "Impossible d’enregistrer les réglages.", "Impossible de redémarrer le jeu.",
    "Réglages…", "Quitter *%*@", "Fermer la fenêtre",
    "Backend graphique Metal", "Metal3", "Metal4"
};

static const char *const kEs[ST_COUNT] = {
    "Ajustes",
    "Para volver a abrir esta ventana, mantén pulsada la tecla Opción al iniciar o pulsa ⌘, en el juego.",
    "Idioma del juego:", "Modo PS4 Pro", "Escalado MetalFX al tamaño de la ventana", "Contador de FPS", "Vibración del mando", "Recordar",
    "Aceptar", "Cancelar",
    ("El juego sigue en marcha. El idioma y el modo PS4 Pro requieren reiniciar y solo cambian si "
     "«Recordar» está activado."),
    "Es necesario reiniciar",
    "El idioma o el modo PS4 Pro cambiará al reiniciar. Se perderá el progreso no guardado.",
    "Reiniciar ahora", "Más tarde", "No se pudieron guardar los ajustes.", "No se pudo reiniciar el juego.",
    "Ajustes…", "Salir de *%*@", "Cerrar ventana",
    "Backend gráfico de Metal", "Metal3", "Metal4"
};

static const char *const kDe[ST_COUNT] = {
    "Einstellungen",
    "Zum erneuten Öffnen beim Start die Wahltaste (Option) halten oder im Spiel ⌘, drücken.",
    "Spielsprache:", "PS4-Pro-Modus", "MetalFX-Hochskalierung auf Fenstergröße", "FPS-Anzeige", "Controller-Vibration", "Merken",
    "OK", "Abbrechen",
    ("Das Spiel läuft weiter. Sprache und PS4-Pro-Modus erfordern einen Neustart und ändern sich nur, wenn "
     "„Merken“ aktiviert ist."),
    "Neustart erforderlich",
    "Sprache oder PS4-Pro-Modus ändern sich nach einem Neustart. Nicht gespeicherter Fortschritt geht verloren.",
    "Jetzt neu starten", "Später", "Die Einstellungen konnten nicht gesichert werden.",
    "Das Spiel konnte nicht neu gestartet werden.",
    "Einstellungen …", "*%*@ beenden", "Fenster schließen",
    "Metal-Grafik-Backend", "Metal3", "Metal4"
};

static const char *const kIt[ST_COUNT] = {
    "Impostazioni",
    "Per riaprire questa finestra, tieni premuto Opzione all’avvio o premi ⌘, nel gioco.",
    "Lingua del gioco:", "Modalità PS4 Pro", "Upscaling MetalFX alla dimensione della finestra", "Contatore FPS", "Vibrazione del controller",
    "Ricorda", "OK", "Annulla",
    ("Il gioco resta in esecuzione. La lingua e la modalità PS4 Pro richiedono un riavvio e cambiano solo se "
     "“Ricorda” è attivo."),
    "Riavvio necessario",
    "La lingua o la modalità PS4 Pro cambierà dopo il riavvio. I progressi non salvati andranno persi.",
    "Riavvia ora", "Più tardi", "Impossibile salvare le impostazioni.", "Impossibile riavviare il gioco.",
    "Impostazioni…", "Esci da *%*@", "Chiudi finestra",
    "Backend grafico Metal", "Metal3", "Metal4"
};

static const char *const kNl[ST_COUNT] = {
    "Instellingen",
    "Houd Option ingedrukt bij het starten of druk in het spel op ⌘, om dit venster opnieuw te openen.",
    "Taal van het spel:", "PS4 Pro-modus", "MetalFX-opschaling naar venstergrootte", "FPS-teller", "Controllertrilling", "Onthoud",
    "OK", "Annuleer",
    ("Het spel blijft actief. Taal en PS4 Pro-modus vereisen een herstart en veranderen alleen als "
     "‘Onthoud’ is ingeschakeld."),
    "Herstart vereist",
    "De taal of PS4 Pro-modus verandert na een herstart. Niet-opgeslagen voortgang gaat verloren.",
    "Herstart nu", "Later", "De instellingen konden niet worden bewaard.", "Het spel kon niet worden herstart.",
    "Instellingen…", "Stop *%*@", "Sluit venster",
    "Metal-grafische backend", "Metal3", "Metal4"
};

static const char *const kPt[ST_COUNT] = {
    "Definições",
    "Para voltar a abrir esta janela, mantenha premida a tecla Opção ao iniciar ou prima ⌘, no jogo.",
    "Idioma do jogo:", "Modo PS4 Pro", "Ampliação MetalFX para o tamanho da janela", "Contador de FPS", "Vibração do comando", "Memorizar",
    "OK", "Cancelar",
    ("O jogo continua em execução. O idioma e o modo PS4 Pro exigem um reinício e só mudam se "
     "“Memorizar” estiver ativado."),
    "É necessário reiniciar",
    "O idioma ou o modo PS4 Pro muda após o reinício. O progresso não guardado será perdido.",
    "Reiniciar agora", "Mais tarde", "Não foi possível guardar as definições.", "Não foi possível reiniciar o jogo.",
    "Definições…", "Sair de *%*@", "Fechar janela",
    "Backend gráfico do Metal", "Metal3", "Metal4"
};

static const char *const kRu[ST_COUNT] = {
    "Настройки",
    "Чтобы снова открыть это окно, удерживайте Option при запуске или нажмите ⌘, в игре.",
    "Язык игры:", "Режим PS4 Pro", "Апскейл MetalFX до размера окна", "Счётчик FPS", "Вибрация контроллера", "Запомнить",
    "OK", "Отмена",
    ("Игра продолжает работать. Язык и режим PS4 Pro меняются после перезапуска и только при включённом "
     "параметре «Запомнить»."),
    "Требуется перезапуск",
    "Язык или режим PS4 Pro изменится после перезапуска. Несохранённый прогресс будет потерян.",
    "Перезапустить", "Позже", "Не удалось сохранить настройки.", "Не удалось перезапустить игру.",
    "Настройки…", "Завершить *%*@", "Закрыть окно",
    "Графический бэкенд Metal", "Metal3", "Metal4"
};

static const char *const kKo[ST_COUNT] = {
    "설정",
    "이 창을 다시 열려면 시작할 때 Option 키를 누르고 있거나 게임 중에 ⌘,를 누르십시오.",
    "게임 언어:", "PS4 Pro 모드", "창 크기로 MetalFX 업스케일", "FPS 표시", "컨트롤러 진동", "기억하기",
    "확인", "취소",
    "게임은 계속 실행됩니다. 언어와 PS4 Pro 모드는 ‘기억하기’가 켜져 있을 때만 재시작 후 변경됩니다.",
    "재시작 필요",
    "언어 또는 PS4 Pro 모드는 재시작 후 변경됩니다. 저장하지 않은 진행 상황은 사라집니다.",
    "지금 재시작", "나중에", "설정을 저장할 수 없습니다.", "게임을 재시작할 수 없습니다.",
    "설정…", "*%*@ 종료", "윈도우 닫기",
    "Metal 그래픽 백엔드", "Metal3", "Metal4"
};

static const char *const kZhT[ST_COUNT] = {
    "設定",
    "若要再次打開此視窗，請在啟動時按住 Option 鍵，或在遊戲中按下 ⌘,。",
    "遊戲語言：", "PS4 Pro 模式", "使用 MetalFX 放大至視窗大小", "FPS 計數器", "控制器震動", "記住設定",
    "好", "取消",
    "遊戲會繼續執行。語言和 PS4 Pro 模式須在開啟「記住設定」時重新啟動才會更改。",
    "需要重新啟動",
    "語言或 PS4 Pro 模式將在重新啟動後更改。未儲存的進度將會遺失。",
    "立即重新啟動", "稍後", "無法儲存設定。", "無法重新啟動遊戲。",
    "設定⋯", "結束*%*@", "關閉視窗",
    "Metal 圖形後端", "Metal3", "Metal4"
};

static const char *const kZhS[ST_COUNT] = {
    "设置",
    "若要再次打开此窗口，请在启动时按住 Option 键，或在游戏中按下 ⌘,。",
    "游戏语言：", "PS4 Pro 模式", "使用 MetalFX 放大至窗口大小", "FPS 计数器", "手柄振动", "记住设置",
    "好", "取消",
    "游戏会继续运行。语言和 PS4 Pro 模式须在开启“记住设置”时重新启动才会更改。",
    "需要重新启动",
    "语言或 PS4 Pro 模式将在重新启动后更改。未保存的进度将会丢失。",
    "立即重新启动", "稍后", "无法保存设置。", "无法重新启动游戏。",
    "设置…", "退出*%*@", "关闭窗口",
    "Metal 图形后端", "Metal3", "Metal4"
};

static const char *const kFi[ST_COUNT] = {
    "Asetukset",
    "Avaa tämä ikkuna uudelleen pitämällä Optio-näppäintä painettuna käynnistettäessä tai painamalla pelissä ⌘,.",
    "Pelin kieli:", "PS4 Pro -tila", "MetalFX-skaalaus ikkunan kokoon", "FPS-laskuri", "Ohjaimen värinä", "Muista",
    "OK", "Kumoa",
    ("Peli jatkuu taustalla. Kieli ja PS4 Pro -tila vaativat uudelleenkäynnistyksen ja muuttuvat vain, jos "
     "”Muista” on valittuna."),
    "Uudelleenkäynnistys vaaditaan",
    "Kieli tai PS4 Pro -tila muuttuu uudelleenkäynnistyksen jälkeen. Tallentamaton edistyminen menetetään.",
    "Käynnistä uudelleen", "Myöhemmin", "Asetuksia ei voitu tallentaa.", "Peliä ei voitu käynnistää uudelleen.",
    "Asetukset…", "Lopeta *%*@", "Sulje ikkuna",
    "Metal-grafiikkataustaosa", "Metal3", "Metal4"
};

static const char *const kSv[ST_COUNT] = {
    "Inställningar",
    "Öppna fönstret igen genom att hålla ned Alternativ vid start eller trycka på ⌘, i spelet.",
    "Spelets språk:", "PS4 Pro-läge", "MetalFX-uppskalning till fönstrets storlek", "FPS-räknare", "Handkontrollens vibration", "Kom ihåg",
    "OK", "Avbryt",
    "Spelet fortsätter. Språk och PS4 Pro-läge kräver en omstart och ändras bara om ”Kom ihåg” är på.",
    "Omstart krävs",
    "Språket eller PS4 Pro-läget ändras efter en omstart. Osparade framsteg går förlorade.",
    "Starta om nu", "Senare", "Inställningarna kunde inte sparas.", "Spelet kunde inte startas om.",
    "Inställningar…", "Avsluta *%*@", "Stäng fönstret",
    "Metal-grafikbackend", "Metal3", "Metal4"
};

static const char *const kDa[ST_COUNT] = {
    "Indstillinger",
    "Åbn vinduet igen ved at holde Alternativ nede ved start eller trykke på ⌘, i spillet.",
    "Spillets sprog:", "PS4 Pro-tilstand", "MetalFX-opskalering til vinduets størrelse", "FPS-tæller", "Controllervibration", "Husk",
    "OK", "Annuller",
    "Spillet fortsætter. Sprog og PS4 Pro-tilstand kræver en genstart og ændres kun, hvis “Husk” er slået til.",
    "Genstart påkrævet",
    "Sproget eller PS4 Pro-tilstanden ændres efter en genstart. Fremskridt, der ikke er gemt, går tabt.",
    "Genstart nu", "Senere", "Indstillingerne kunne ikke gemmes.", "Spillet kunne ikke genstartes.",
    "Indstillinger…", "Slut *%*@", "Luk vindue",
    "Metal-grafikbackend", "Metal3", "Metal4"
};

static const char *const kNo[ST_COUNT] = {
    "Innstillinger",
    "Åpne vinduet igjen ved å holde nede Tilvalg ved start eller trykke på ⌘, i spillet.",
    "Spillets språk:", "PS4 Pro-modus", "MetalFX-oppskalering til vindusstørrelsen", "FPS-teller", "Kontrollervibrasjon", "Husk",
    "OK", "Avbryt",
    "Spillet fortsetter. Språk og PS4 Pro-modus krever omstart og endres bare hvis «Husk» er på.",
    "Omstart kreves",
    "Språket eller PS4 Pro-modusen endres etter en omstart. Fremgang som ikke er lagret, går tapt.",
    "Start på nytt nå", "Senere", "Innstillingene kunne ikke lagres.", "Spillet kunne ikke startes på nytt.",
    "Innstillinger…", "Avslutt *%*@", "Lukk vindu",
    "Metal-grafikkbackend", "Metal3", "Metal4"
};

static const char *const kPl[ST_COUNT] = {
    "Ustawienia",
    "Aby ponownie otworzyć to okno, przytrzymaj Option przy uruchamianiu lub naciśnij ⌘, w grze.",
    "Język gry:", "Tryb PS4 Pro", "Skalowanie MetalFX do rozmiaru okna", "Licznik FPS", "Wibracje kontrolera", "Zapamiętaj",
    "OK", "Anuluj",
    ("Gra działa dalej. Język i tryb PS4 Pro wymagają ponownego uruchomienia i zmienią się tylko, gdy "
     "włączono „Zapamiętaj”."),
    "Wymagane ponowne uruchomienie",
    "Język lub tryb PS4 Pro zmieni się po ponownym uruchomieniu. Niezapisane postępy zostaną utracone.",
    "Uruchom ponownie", "Później", "Nie udało się zapisać ustawień.", "Nie udało się ponownie uruchomić gry.",
    "Ustawienia…", "Zakończ *%*@", "Zamknij okno",
    "Backend graficzny Metal", "Metal3", "Metal4"
};

static const char *const kPtBr[ST_COUNT] = {
    "Ajustes",
    "Para abrir esta janela novamente, mantenha Option pressionada ao iniciar ou pressione ⌘, no jogo.",
    "Idioma do jogo:", "Modo PS4 Pro", "Upscaling MetalFX para o tamanho da janela", "Contador de FPS", "Vibração do controle", "Lembrar",
    "OK", "Cancelar",
    ("O jogo continua em execução. O idioma e o modo PS4 Pro exigem reinício e só mudam se "
     "“Lembrar” estiver ativado."),
    "É necessário reiniciar",
    "O idioma ou o modo PS4 Pro mudará após o reinício. O progresso não salvo será perdido.",
    "Reiniciar agora", "Mais tarde", "Não foi possível salvar os ajustes.", "Não foi possível reiniciar o jogo.",
    "Ajustes…", "Encerrar *%*@", "Fechar janela",
    "Backend gráfico do Metal", "Metal3", "Metal4"
};

static const char *const kTr[ST_COUNT] = {
    "Ayarlar",
    "Bu pencereyi yeniden açmak için başlatırken Option tuşunu basılı tutun veya oyunda ⌘, tuşlarına basın.",
    "Oyun dili:", "PS4 Pro modu", "Pencere boyutuna MetalFX ölçekleme", "FPS sayacı", "Kumanda titreşimi", "Hatırla",
    "Tamam", "Vazgeç",
    ("Oyun çalışmaya devam eder. Dil ve PS4 Pro modu yeniden başlatma gerektirir ve yalnızca “Hatırla” "
     "açıksa değişir."),
    "Yeniden başlatma gerekli",
    "Dil veya PS4 Pro modu yeniden başlatmadan sonra değişir. Kaydedilmemiş ilerleme kaybolur.",
    "Şimdi Yeniden Başlat", "Daha Sonra", "Ayarlar kaydedilemedi.", "Oyun yeniden başlatılamadı.",
    "Ayarlar…", "*%*@ Uygulamasından Çık", "Pencereyi Kapat",
    "Metal grafik arka ucu", "Metal3", "Metal4"
};

static const char *const kAr[ST_COUNT] = {
    "الإعدادات",
    "لفتح هذه النافذة مجددًا، اضغط مطولًا على Option عند التشغيل أو اضغط على ⌘, داخل اللعبة.",
    "لغة اللعبة:", "وضع PS4 Pro", "رفع الدقة إلى حجم النافذة باستخدام MetalFX", "عداد الإطارات FPS", "اهتزاز وحدة التحكم", "تذكّر",
    "موافق", "إلغاء",
    "تستمر اللعبة في العمل. تتطلب اللغة ووضع PS4 Pro إعادة التشغيل، ولا يتغيران إلا عند تفعيل «تذكّر».",
    "يلزم إعادة التشغيل",
    "ستتغير اللغة أو وضع PS4 Pro بعد إعادة التشغيل. سيُفقد التقدم غير المحفوظ.",
    "إعادة التشغيل الآن", "لاحقًا", "تعذر حفظ الإعدادات.", "تعذرت إعادة تشغيل اللعبة.",
    "الإعدادات…", "إنهاء *%*@", "إغلاق النافذة",
    "محرك الرسوميات الخلفي لـ Metal", "Metal3", "Metal4"
};

static const char *const kCs[ST_COUNT] = {
    "Nastavení",
    "Toto okno znovu otevřete podržením klávesy Option při spuštění nebo stisknutím ⌘, ve hře.",
    "Jazyk hry:", "Režim PS4 Pro", "Zvětšení MetalFX na velikost okna", "Počítadlo FPS", "Vibrace ovladače", "Zapamatovat",
    "OK", "Zrušit",
    "Hra běží dál. Jazyk a režim PS4 Pro vyžadují restart a změní se, jen když je zapnuto „Zapamatovat“.",
    "Je nutný restart",
    "Jazyk nebo režim PS4 Pro se změní po restartu. Neuložený postup bude ztracen.",
    "Restartovat", "Později", "Nastavení se nepodařilo uložit.", "Hru se nepodařilo restartovat.",
    "Nastavení…", "Ukončit *%*@", "Zavřít okno",
    "Grafický backend Metal", "Metal3", "Metal4"
};

static const char *const kHu[ST_COUNT] = {
    "Beállítások",
    ("Az ablak újbóli megnyitásához tartsa lenyomva az Option billentyűt indításkor, vagy nyomja meg a ⌘, "
     "billentyűket a játékban."),
    "A játék nyelve:", "PS4 Pro mód", "MetalFX-felskálázás az ablak méretére", "FPS-számláló", "Kontroller rezgése", "Megjegyzés",
    "OK", "Mégsem",
    ("A játék tovább fut. A nyelv és a PS4 Pro mód újraindítást igényel, és csak akkor változik, ha a "
     "„Megjegyzés” be van kapcsolva."),
    "Újraindítás szükséges",
    "A nyelv vagy a PS4 Pro mód újraindítás után változik. A nem mentett előrehaladás elvész.",
    "Újraindítás most", "Később", "A beállításokat nem sikerült menteni.", "A játékot nem sikerült újraindítani.",
    "Beállítások…", "Kilépés innen: *%*@", "Ablak bezárása",
    "Metal grafikus háttérrendszer", "Metal3", "Metal4"
};

static const char *const kEl[ST_COUNT] = {
    "Ρυθμίσεις",
    "Για να ανοίξετε ξανά αυτό το παράθυρο, κρατήστε πατημένο το Option κατά την εκκίνηση ή πατήστε ⌘, στο παιχνίδι.",
    "Γλώσσα παιχνιδιού:", "Λειτουργία PS4 Pro", "Αναβάθμιση MetalFX στο μέγεθος του παραθύρου", "Μετρητής FPS", "Δόνηση χειριστηρίου",
    "Απομνημόνευση", "OK", "Ακύρωση",
    ("Το παιχνίδι συνεχίζει να εκτελείται. Η γλώσσα και η λειτουργία PS4 Pro απαιτούν επανεκκίνηση και αλλάζουν "
     "μόνο αν είναι ενεργή η «Απομνημόνευση»."),
    "Απαιτείται επανεκκίνηση",
    "Η γλώσσα ή η λειτουργία PS4 Pro θα αλλάξει μετά την επανεκκίνηση. Η μη αποθηκευμένη πρόοδος θα χαθεί.",
    "Επανεκκίνηση τώρα", "Αργότερα", "Δεν ήταν δυνατή η αποθήκευση των ρυθμίσεων.",
    "Δεν ήταν δυνατή η επανεκκίνηση του παιχνιδιού.",
    "Ρυθμίσεις…", "Τερματισμός *%*@", "Κλείσιμο παραθύρου",
    "Γραφικό backend Metal", "Metal3", "Metal4"
};

static const char *const kRo[ST_COUNT] = {
    "Configurări",
    "Pentru a redeschide această fereastră, țineți apăsat Option la lansare sau apăsați ⌘, în joc.",
    "Limba jocului:", "Mod PS4 Pro", "Scalare MetalFX la dimensiunea ferestrei", "Contor FPS", "Vibrația controlerului", "Memorează",
    "OK", "Anulați",
    ("Jocul continuă să ruleze. Limba și modul PS4 Pro necesită o repornire și se schimbă doar dacă "
     "„Memorează” este activat."),
    "Este necesară repornirea",
    "Limba sau modul PS4 Pro se va schimba după repornire. Progresul nesalvat se va pierde.",
    "Reporniți acum", "Mai târziu", "Configurările nu au putut fi salvate.", "Jocul nu a putut fi repornit.",
    "Configurări…", "Închideți *%*@", "Închideți fereastra",
    "Backend grafic Metal", "Metal3", "Metal4"
};

static const char *const kTh[ST_COUNT] = {
    "การตั้งค่า",
    "หากต้องการเปิดหน้าต่างนี้อีกครั้ง ให้กด Option ค้างไว้ขณะเปิดเกม หรือกด ⌘, ในเกม",
    "ภาษาของเกม:", "โหมด PS4 Pro", "ขยายภาพด้วย MetalFX ให้เท่ากับขนาดหน้าต่าง", "ตัวนับ FPS", "การสั่นของคอนโทรลเลอร์", "จดจำ",
    "ตกลง", "ยกเลิก",
    "เกมจะทำงานต่อไป ภาษาและโหมด PS4 Pro ต้องเริ่มเกมใหม่ และจะเปลี่ยนเมื่อเปิด “จดจำ” เท่านั้น",
    "ต้องเริ่มเกมใหม่",
    "ภาษาหรือโหมด PS4 Pro จะเปลี่ยนหลังจากเริ่มเกมใหม่ ความคืบหน้าที่ยังไม่ได้บันทึกจะหายไป",
    "เริ่มใหม่ตอนนี้", "ภายหลัง", "ไม่สามารถบันทึกการตั้งค่าได้", "ไม่สามารถเริ่มเกมใหม่ได้",
    "การตั้งค่า…", "ออกจาก *%*@", "ปิดหน้าต่าง",
    "แบ็กเอนด์กราฟิก Metal", "Metal3", "Metal4"
};

static const char *const kVi[ST_COUNT] = {
    "Cài đặt",
    "Để mở lại cửa sổ này, hãy giữ Option khi khởi chạy hoặc nhấn ⌘, trong trò chơi.",
    "Ngôn ngữ trò chơi:", "Chế độ PS4 Pro", "Nâng độ phân giải MetalFX theo kích thước cửa sổ", "Bộ đếm FPS", "Rung tay cầm", "Ghi nhớ",
    "OK", "Hủy",
    ("Trò chơi vẫn tiếp tục chạy. Ngôn ngữ và chế độ PS4 Pro cần khởi động lại và chỉ thay đổi nếu "
     "“Ghi nhớ” được bật."),
    "Cần khởi động lại",
    "Ngôn ngữ hoặc chế độ PS4 Pro sẽ thay đổi sau khi khởi động lại. Tiến trình chưa lưu sẽ bị mất.",
    "Khởi động lại ngay", "Để sau", "Không thể lưu cài đặt.", "Không thể khởi động lại trò chơi.",
    "Cài đặt…", "Thoát *%*@", "Đóng cửa sổ",
    "Backend đồ họa Metal", "Metal3", "Metal4"
};

static const char *const kId[ST_COUNT] = {
    "Pengaturan",
    "Untuk membuka jendela ini lagi, tahan Option saat meluncurkan atau tekan ⌘, di dalam game.",
    "Bahasa game:", "Mode PS4 Pro", "Peningkatan resolusi MetalFX ke ukuran jendela", "Penghitung FPS", "Getaran kontroler", "Ingat",
    "OK", "Batalkan",
    "Game tetap berjalan. Bahasa dan mode PS4 Pro memerlukan mulai ulang dan hanya berubah jika “Ingat” aktif.",
    "Perlu dimulai ulang",
    "Bahasa atau mode PS4 Pro akan berubah setelah dimulai ulang. Kemajuan yang belum disimpan akan hilang.",
    "Mulai Ulang Sekarang", "Nanti", "Pengaturan tidak dapat disimpan.", "Game tidak dapat dimulai ulang.",
    "Pengaturan…", "Keluar dari *%*@", "Tutup Jendela",
    "Backend grafis Metal", "Metal3", "Metal4"
};

static const char *const *const kTexts[PS4_LANG_COUNT] = {
    kJa, kEn, kFr, kEs, kDe, kIt, kNl, kPt, kRu,   kKo, kZhT, kZhS, kFi, kSv, kDa,
    kNo, kPl, kPtBr, kEn, kTr, kEs, kAr, kFr, kCs, kHu, kEl,  kRo,  kTh, kVi, kId,
};

const char *ps4_settings_text(int lang, Ps4SettingsText id) {
    return (lang >= 0 && lang < PS4_LANG_COUNT ? kTexts[lang] : kEn)[id];
}
