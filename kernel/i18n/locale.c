/*
 * kernel/i18n/locale.c — OcarinaOs UI Localization
 *
 * All strings are ASCII-safe (no multi-byte UTF-8) so every glyph maps
 * directly to a byte index in the Terminus PSF2 font table.
 *
 * Terminal output and shell commands are always English — locale only
 * affects wizard pages and taskbar popup labels.
 */

#include "locale.h"

/* ── String table [language][string_id] ──────────────────────────────────── */
static const char * const g_strtab[LANG_COUNT][S_COUNT] = {

/* ──────────────────────────── LANG_EN — English ──────────────────────────── */
[LANG_EN] = {
    /* Navigation */
    "Continue >", "< Back", "Start OcarinaOs",
    /* Welcome */
    "Welcome to OcarinaOs",
    "Your new operating system is ready to set up.",
    /* Language */
    "Language",
    "Choose your preferred display language.",
    /* Account */
    "Create Your Account",
    "Set up a username to personalize your experience.",
    "Username", "Password", "Optional", "Required",
    /* Keyboard */
    "Keyboard Layout",
    "Choose the physical layout of your keyboard.",
    /* Date & Time */
    "Date & Time",
    "Set the current date and time for your system.",
    /* Sound */
    "Sound",
    "Configure your audio output and input devices.",
    "Skip",
    /* Disk */
    "Disk Setup",
    "Select a disk and partition for the installation.",
    /* Done */
    "All Done!",
    "Your system is configured and ready. Welcome!",
    /* Taskbar */
    "Keyboard", "+ Add Language", "< Back", "Add Language",
    "Wi-Fi", "Bluetooth", "Network", "Volume", "Microphone",
    "Calendar", "Notifications",
},

/* ──────────────────────────── LANG_HU — Magyar ───────────────────────────── */
[LANG_HU] = {
    "Tovabb >", "< Vissza", "OcarinaOs inditasa",
    "Udvozli az OcarinaOs!",
    "Az uj operacios rendszer beallitasra kesz.",
    "Nyelv",
    "Valassza ki a megjelenites nyelvjet.",
    "Fiok letrehozasa",
    "Adja meg a felhasznalonevt a személyre szabott elmelenyhez.",
    "Felhasznalonev", "Jelszo", "Nem kotelezo", "Kotelezo",
    "Billentyuzetkiosztas",
    "Valassza ki a billentyuzet-kiosztast.",
    "Datum es Ido",
    "Allitsa be az aktualis datumot es idot.",
    "Hang",
    "Allitsa be a hangkimeneti es bemeneti eszkozoket.",
    "Kihagyas",
    "Lemez beallitasa",
    "Valasszon lemezt es participot a telepiteshez.",
    "Kesz!",
    "A rendszer be van allitva. Udvozoljuk!",
    "Billentyuzet", "+ Nyelv hozzaadasa", "< Vissza", "Nyelv hozzaadasa",
    "Wi-Fi", "Bluetooth", "Halozat", "Hangerosseg", "Mikrofon",
    "Naptar", "Ertesitesek",
},

/* ──────────────────────────── LANG_DE — Deutsch ──────────────────────────── */
[LANG_DE] = {
    "Weiter >", "< Zuruck", "OcarinaOs starten",
    "Willkommen bei OcarinaOs!",
    "Ihr neues Betriebssystem ist bereit zur Einrichtung.",
    "Sprache",
    "Wahlen Sie Ihre bevorzugte Anzeigesprache.",
    "Konto erstellen",
    "Legen Sie einen Benutzernamen fur Ihr System fest.",
    "Benutzername", "Passwort", "Optional", "Erforderlich",
    "Tastaturlayout",
    "Wahlen Sie das physische Layout Ihrer Tastatur.",
    "Datum & Uhrzeit",
    "Stellen Sie Datum und Uhrzeit des Systems ein.",
    "Ton",
    "Konfigurieren Sie Audio-Ein- und Ausgabegerate.",
    "Uberspringen",
    "Datentrager",
    "Wahlen Sie einen Datentrager fur die Installation.",
    "Fertig!",
    "Ihr System ist eingerichtet und bereit. Willkommen!",
    "Tastatur", "+ Sprache hinzufugen", "< Zuruck", "Sprache hinzufugen",
    "WLAN", "Bluetooth", "Netzwerk", "Lautstarke", "Mikrofon",
    "Kalender", "Benachrichtigungen",
},

/* ──────────────────────────── LANG_FR — Francais ─────────────────────────── */
[LANG_FR] = {
    "Continuer >", "< Retour", "Demarrer OcarinaOs",
    "Bienvenue sur OcarinaOs!",
    "Votre nouveau systeme est pret a etre configure.",
    "Langue",
    "Choisissez votre langue d'affichage preferee.",
    "Creer un compte",
    "Definissez un nom d'utilisateur pour personnaliser votre experience.",
    "Nom d'utilisateur", "Mot de passe", "Optionnel", "Requis",
    "Disposition du clavier",
    "Choisissez la disposition physique de votre clavier.",
    "Date et heure",
    "Definissez la date et l'heure actuelles du systeme.",
    "Son",
    "Configurez vos peripheriques audio d'entree et de sortie.",
    "Ignorer",
    "Configuration du disque",
    "Selectionnez un disque pour l'installation.",
    "Termine!",
    "Votre systeme est configure et pret. Bienvenue!",
    "Clavier", "+ Ajouter une langue", "< Retour", "Ajouter une langue",
    "Wi-Fi", "Bluetooth", "Reseau", "Volume", "Microphone",
    "Calendrier", "Notifications",
},

/* ──────────────────────────── LANG_ES — Espanol ──────────────────────────── */
[LANG_ES] = {
    "Continuar >", "< Atras", "Iniciar OcarinaOs",
    "Bienvenido a OcarinaOs!",
    "Su nuevo sistema operativo esta listo para configurar.",
    "Idioma",
    "Elija su idioma de visualizacion preferido.",
    "Crear cuenta",
    "Configure un nombre de usuario para personalizar su experiencia.",
    "Nombre de usuario", "Contrasena", "Opcional", "Obligatorio",
    "Disposicion del teclado",
    "Elija la disposicion fisica de su teclado.",
    "Fecha y hora",
    "Establezca la fecha y hora actuales del sistema.",
    "Sonido",
    "Configure sus dispositivos de audio de entrada y salida.",
    "Omitir",
    "Configuracion del disco",
    "Seleccione un disco para la instalacion.",
    "Listo!",
    "Su sistema esta configurado y listo. Bienvenido!",
    "Teclado", "+ Agregar idioma", "< Atras", "Agregar idioma",
    "Wi-Fi", "Bluetooth", "Red", "Volumen", "Microfono",
    "Calendario", "Notificaciones",
},

/* ──────────────────────────── LANG_IT — Italiano ─────────────────────────── */
[LANG_IT] = {
    "Continua >", "< Indietro", "Avvia OcarinaOs",
    "Benvenuto in OcarinaOs!",
    "Il tuo nuovo sistema operativo e pronto per la configurazione.",
    "Lingua",
    "Scegli la lingua di visualizzazione preferita.",
    "Crea account",
    "Imposta un nome utente per personalizzare la tua esperienza.",
    "Nome utente", "Password", "Opzionale", "Obbligatorio",
    "Layout della tastiera",
    "Scegli il layout fisico della tua tastiera.",
    "Data e ora",
    "Imposta la data e l'ora correnti del sistema.",
    "Audio",
    "Configura i tuoi dispositivi audio di ingresso e uscita.",
    "Salta",
    "Configurazione disco",
    "Seleziona un disco per l'installazione.",
    "Fatto!",
    "Il sistema e configurato e pronto. Benvenuto!",
    "Tastiera", "+ Aggiungi lingua", "< Indietro", "Aggiungi lingua",
    "Wi-Fi", "Bluetooth", "Rete", "Volume", "Microfono",
    "Calendario", "Notifiche",
},

/* ──────────────────────────── LANG_PT — Portugues ────────────────────────── */
[LANG_PT] = {
    "Continuar >", "< Voltar", "Iniciar OcarinaOs",
    "Bem-vindo ao OcarinaOs!",
    "Seu novo sistema operacional esta pronto para configurar.",
    "Idioma",
    "Escolha o idioma de exibicao preferido.",
    "Criar conta",
    "Configure um nome de usuario para personalizar sua experiencia.",
    "Nome de usuario", "Senha", "Opcional", "Obrigatorio",
    "Layout do teclado",
    "Escolha o layout fisico do seu teclado.",
    "Data e Hora",
    "Defina a data e hora atuais do sistema.",
    "Som",
    "Configure seus dispositivos de audio de entrada e saida.",
    "Pular",
    "Configuracao do disco",
    "Selecione um disco para a instalacao.",
    "Concluido!",
    "Seu sistema esta configurado e pronto. Bem-vindo!",
    "Teclado", "+ Adicionar idioma", "< Voltar", "Adicionar idioma",
    "Wi-Fi", "Bluetooth", "Rede", "Volume", "Microfone",
    "Calendario", "Notificacoes",
},

/* ──────────────────────────── LANG_PL — Polski ───────────────────────────── */
[LANG_PL] = {
    "Dalej >", "< Cofnij", "Uruchom OcarinaOs",
    "Witamy w OcarinaOs!",
    "Nowy system operacyjny jest gotowy do konfiguracji.",
    "Jezyk",
    "Wybierz preferowany jezyk wyswietlania.",
    "Utworz konto",
    "Ustaw nazwe uzytkownika, aby spersonalizowac swoje doswiadczenie.",
    "Nazwa uzytkownika", "Haslo", "Opcjonalne", "Wymagane",
    "Uklad klawiatury",
    "Wybierz fizyczny uklad swojej klawiatury.",
    "Data i godzina",
    "Ustaw aktualna date i godzine systemu.",
    "Dzwiek",
    "Skonfiguruj urzadzenia audio wejsciowe i wyjsciowe.",
    "Pominij",
    "Konfiguracja dysku",
    "Wybierz dysk do instalacji systemu.",
    "Gotowe!",
    "System jest skonfigurowany i gotowy. Witamy!",
    "Klawiatura", "+ Dodaj jezyk", "< Cofnij", "Dodaj jezyk",
    "Wi-Fi", "Bluetooth", "Siec", "Glosnosc", "Mikrofon",
    "Kalendarz", "Powiadomienia",
},

/* ──────────────────────────── LANG_NL — Nederlands ──────────────────────── */
[LANG_NL] = {
    "Volgende >", "< Terug", "OcarinaOs starten",
    "Welkom bij OcarinaOs!",
    "Uw nieuwe besturingssysteem is klaar om in te stellen.",
    "Taal",
    "Kies uw voorkeurstaal voor de weergave.",
    "Account aanmaken",
    "Stel een gebruikersnaam in om uw ervaring te personaliseren.",
    "Gebruikersnaam", "Wachtwoord", "Optioneel", "Verplicht",
    "Toetsenbordindeling",
    "Kies de fysieke indeling van uw toetsenbord.",
    "Datum en tijd",
    "Stel de huidige datum en tijd van het systeem in.",
    "Geluid",
    "Configureer uw audio-invoer- en uitvoerapparaten.",
    "Overslaan",
    "Schijfinstallatie",
    "Selecteer een schijf voor de installatie.",
    "Klaar!",
    "Uw systeem is geconfigureerd en klaar. Welkom!",
    "Toetsenbord", "+ Taal toevoegen", "< Terug", "Taal toevoegen",
    "Wi-Fi", "Bluetooth", "Netwerk", "Volume", "Microfoon",
    "Kalender", "Meldingen",
},

/* ──────────────────────────── LANG_SV — Svenska ──────────────────────────── */
[LANG_SV] = {
    "Nasta >", "< Tillbaka", "Starta OcarinaOs",
    "Valkommen till OcarinaOs!",
    "Ditt nya operativsystem ar redo att installeras.",
    "Sprak",
    "Valj ditt foredragna visningssprak.",
    "Skapa konto",
    "Skapa ett anvandarnamn for att anpassa din upplevelse.",
    "Anvandarnamn", "Losenord", "Valfritt", "Kravs",
    "Tangentbordslayout",
    "Valj den fysiska layouten for ditt tangentbord.",
    "Datum och tid",
    "Stall in aktuellt datum och tid for systemet.",
    "Ljud",
    "Konfigurera dina ljudenheter for in- och utmatning.",
    "Hoppa over",
    "Diskinstallning",
    "Valj en disk for installationen.",
    "Klart!",
    "Ditt system ar konfigurerat och redo. Valkommen!",
    "Tangentbord", "+ Lagg till sprak", "< Tillbaka", "Lagg till sprak",
    "Wi-Fi", "Bluetooth", "Natverk", "Volym", "Mikrofon",
    "Kalender", "Aviseringar",
},

/* ──────────────────────────── LANG_CS — Cestina ──────────────────────────── */
[LANG_CS] = {
    "Pokracovat >", "< Zpet", "Spustit OcarinaOs",
    "Vitejte v OcarinaOs!",
    "Vas novy operacni system je pripraven k nastaveni.",
    "Jazyk",
    "Zvolte preferovany jazyk zobrazeni.",
    "Vytvorit ucet",
    "Nastavte uzivatelske jmeno pro prizpusobeni sve zkusenosti.",
    "Uzivatelske jmeno", "Heslo", "Volitelne", "Povinne",
    "Rozvrzeni klavesnice",
    "Zvolte fyzicke rozvrzeni sve klavesnice.",
    "Datum a cas",
    "Nastavte aktualni datum a cas systemu.",
    "Zvuk",
    "Nakonfigurujte sve zvukove vstupni a vystupni zarizeni.",
    "Preskocit",
    "Nastaveni disku",
    "Vyberte disk pro instalaci systemu.",
    "Hotovo!",
    "Vas system je nakonfigurovan a pripraven. Vitejte!",
    "Klavesnice", "+ Pridat jazyk", "< Zpet", "Pridat jazyk",
    "Wi-Fi", "Bluetooth", "Sit", "Hlasitost", "Mikrofon",
    "Kalendar", "Oznameni",
},

/* ──────────────────────────── LANG_RO — Romana ───────────────────────────── */
[LANG_RO] = {
    "Continuare >", "< Inapoi", "Porneste OcarinaOs",
    "Bun venit in OcarinaOs!",
    "Noul dvs. sistem de operare este gata de configurare.",
    "Limba",
    "Alegeti limba de afisare preferata.",
    "Creati cont",
    "Setati un nume de utilizator pentru a personaliza experienta.",
    "Nume de utilizator", "Parola", "Optional", "Obligatoriu",
    "Aspect tastatura",
    "Alegeti aspectul fizic al tastaturii dvs.",
    "Data si ora",
    "Setati data si ora curenta ale sistemului.",
    "Sunet",
    "Configurati dispozitivele audio de intrare si iesire.",
    "Sari",
    "Configurare disc",
    "Selectati un disc pentru instalare.",
    "Gata!",
    "Sistemul dvs. este configurat si gata. Bun venit!",
    "Tastatura", "+ Adaugati limba", "< Inapoi", "Adaugati limba",
    "Wi-Fi", "Bluetooth", "Retea", "Volum", "Microfon",
    "Calendar", "Notificari",
},

/* ──────────────────────────── LANG_TR — Turkce ───────────────────────────── */
[LANG_TR] = {
    "Devam >", "< Geri", "OcarinaOs'u Baslat",
    "OcarinaOs'a Hosgeldiniz!",
    "Yeni isletim sisteminiz kurulmaya hazir.",
    "Dil",
    "Tercih ettiginiz goruntuleme dilini secin.",
    "Hesap Olustur",
    "Deneyiminizi kisisellestirecek bir kullanici adi belirleyin.",
    "Kullanici adi", "Sifre", "Istege bagli", "Zorunlu",
    "Klavye Duzeni",
    "Klavyenizin fiziksel duzenini secin.",
    "Tarih ve Saat",
    "Sistemin gecerli tarih ve saatini ayarlayin.",
    "Ses",
    "Ses giris ve cikis cihazlarinizi yapilandirin.",
    "Atla",
    "Disk Kurulumu",
    "Kurulum icin bir disk secin.",
    "Tamamlandi!",
    "Sisteminiz yapilandirildi ve hazir. Hosgeldiniz!",
    "Klavye", "+ Dil ekle", "< Geri", "Dil ekle",
    "Wi-Fi", "Bluetooth", "Ag", "Ses", "Mikrofon",
    "Takvim", "Bildirimler",
},

/* ──────────────────────────── LANG_FI — Suomi ────────────────────────────── */
[LANG_FI] = {
    "Jatka >", "< Takaisin", "Kaynnista OcarinaOs",
    "Tervetuloa OcarinaOs-jarjestelmaan!",
    "Uusi kayttojärjestelmasi on valmis asennettavaksi.",
    "Kieli",
    "Valitse haluamasi naytön kieli.",
    "Luo tili",
    "Maarita kayttajanimi kokemuksesi mukauttamista varten.",
    "Kayttajanimi", "Salasana", "Valinnainen", "Pakollinen",
    "Nappaimiston asettelu",
    "Valitse nappaimistosi fyysinen asettelu.",
    "Paiva ja aika",
    "Aseta jarjestelman nykyinen paiva ja aika.",
    "Aani",
    "Maarita aanitulo- ja -lahtolaitteet.",
    "Ohita",
    "Levyasennus",
    "Valitse asennuslevy.",
    "Valmis!",
    "Jarjestelmasi on maaritetty ja valmis. Tervetuloa!",
    "Nappaimisto", "+ Lisaa kieli", "< Takaisin", "Lisaa kieli",
    "Wi-Fi", "Bluetooth", "Verkko", "Aanenvoimakkuus", "Mikrofoni",
    "Kalenteri", "Ilmoitukset",
},

/* ──────────────────────────── LANG_NO — Norsk ────────────────────────────── */
[LANG_NO] = {
    "Neste >", "< Tilbake", "Start OcarinaOs",
    "Velkommen til OcarinaOs!",
    "Ditt nye operativsystem er klart til a konfigureres.",
    "Sprak",
    "Velg ditt foretrukne visningssprak.",
    "Opprett konto",
    "Angi et brukernavn for a tilpasse opplevelsen din.",
    "Brukernavn", "Passord", "Valgfritt", "Pakrevd",
    "Tastaturlayout",
    "Velg det fysiske layoutet til tastaturet ditt.",
    "Dato og tid",
    "Angi gjeldende dato og tid for systemet.",
    "Lyd",
    "Konfigurer lydenheter for inn- og utdata.",
    "Hopp over",
    "Diskinstallasjon",
    "Velg en disk for installasjonen.",
    "Ferdig!",
    "Systemet ditt er konfigurert og klart. Velkommen!",
    "Tastatur", "+ Legg til sprak", "< Tilbake", "Legg til sprak",
    "Wi-Fi", "Bluetooth", "Nettverk", "Volum", "Mikrofon",
    "Kalender", "Varsler",
},

}; /* end g_strtab */

/* ── Runtime state ───────────────────────────────────────────────────────── */
static lang_id_t g_lang = LANG_EN;

static int lc_eq(const char *a, const char *b){
    while(*a && *b) if(*a++!=*b++) return 0;
    return *a==*b;
}

void locale_set_code(const char *code){
    static const char * const codes[LANG_COUNT] = {
        "en","hu","de","fr","es","it","pt","pl","nl","sv","cs","ro","tr","fi","no"
    };
    for(int i=0;i<LANG_COUNT;i++){
        if(lc_eq(code,codes[i])){ g_lang=(lang_id_t)i; return; }
    }
    g_lang = LANG_EN; /* default fallback */
}

void locale_set(lang_id_t id){
    if(id>=0&&id<LANG_COUNT) g_lang=id;
}

lang_id_t locale_get(void){ return g_lang; }

const char *loc(str_id_t id){
    if(id<0||id>=S_COUNT) return "";
    const char *s = g_strtab[g_lang][id];
    return s ? s : g_strtab[LANG_EN][id]; /* fallback to English */
}
