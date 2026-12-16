#include "I18nManager.h"

namespace sony::devicecenter {

I18nManager& I18nManager::instance() {
    static I18nManager s_instance;
    return s_instance;
}

I18nManager::I18nManager() {
    _initTranslations();
}

QVariantList I18nManager::availableLanguages() const {
    QVariantList list;
    list.append(QVariantMap{{"code", "en"},    {"name", "English"}});
    list.append(QVariantMap{{"code", "pt_BR"}, {"name", "Português"}});
    list.append(QVariantMap{{"code", "es"},    {"name", "Español"}});
    list.append(QVariantMap{{"code", "de"},    {"name", "Deutsch"}});
    list.append(QVariantMap{{"code", "fr"},    {"name", "Français"}});
    list.append(QVariantMap{{"code", "ja"},    {"name", "日本語"}});
    return list;
}

QString I18nManager::translate(const QString& key, const QString& langCode) const {
    auto langIt = _strings.find(langCode);
    if (langIt != _strings.end()) {
        auto keyIt = langIt->find(key);
        if (keyIt != langIt->end()) {
            return *keyIt;
        }
    }
    // Fallback to English
    auto enIt = _strings.find("en");
    if (enIt != _strings.end()) {
        auto keyIt = enIt->find(key);
        if (keyIt != enIt->end()) {
            return *keyIt;
        }
    }
    return key;
}

void I18nManager::_initTranslations() {
    // English (en) - Source
    auto& en = _strings["en"];
    en["nav_overview"]        = "Overview";
    en["nav_noise_control"]   = "Noise Control";
    en["nav_equalizer"]       = "Equalizer";
    en["nav_audio_features"]  = "Audio Features";
    en["nav_device_switcher"] = "Device Switcher";
    en["nav_settings"]        = "Settings";

    en["settings_eyebrow"]    = "Preferences & Details";
    en["settings_title"]      = "Settings";
    en["settings_subtitle"]   = "System startup, language selection, application version, and community links.";
    en["system_preferences"]  = "System & Interface";
    en["init_with_os"]        = "Launch at System Startup";
    en["init_with_os_desc"]   = "Automatically launch Sony Device Center when you log in to your desktop.";
    en["language"]            = "Display Language";
    en["language_desc"]       = "Select your preferred language for the user interface.";
    en["about_app"]           = "About Application";
    en["disclaimer"]         = "Sony Device Center is an independent open-source project, free for anyone to use, study and modify. It is not affiliated with, endorsed by, or connected to Sony Corporation. Sony and all product names are trademarks of their respective owners.";
    en["app_version"]         = "Version";
    en["links_support"]       = "Community & Support";
    en["donate_desc"]         = "Enjoying Sony Device Center? Support the development or check out the open-source repository.";
    en["btn_github"]          = "GitHub";
    en["btn_donate"]          = "Donate";

    en["connected"]           = "Connected";
    en["disconnected"]        = "Disconnected";
    en["battery"]             = "Battery";
    en["charging"]            = "Charging";
    en["ready"]               = "Ready";
    en["noise_cancelling"]    = "Noise Cancelling";
    en["ambient_sound"]       = "Ambient Sound";
    en["noise_control_off"]   = "Off";
    en["ambient_level"]       = "Ambient Level";
    en["focus_on_voice"]      = "Focus on Voice";
    en["clear_bass"]          = "Clear Bass";
    en["active"]              = "Active";
    en["connect"]             = "Connect";
    en["available"]           = "Available";
    en["paired"]              = "Paired";

    en["mp_headphone_section"]    = "On this headphone";
    en["mp_pc_section"]           = "Paired with this computer";
    en["mp_connected_count"]      = "%1 of 2 connected";
    en["mp_refresh"]              = "Refresh";
    en["mp_status_playing"]       = "Playing";
    en["mp_status_connected_slot"] = "Connected · slot %1";
    en["mp_status_paired"]        = "Paired";
    en["mp_this_pc"]              = "This PC";
    en["mp_switch_playback"]      = "Switch playback here";
    en["mp_switch_to_device"]     = "Switch to this device";
    en["mp_disconnect"]           = "Disconnect";
    en["mp_empty_loaded"]         = "No saved devices reported by the headphone — Refresh";
    en["mp_empty_loading"]        = "Reading devices from the headphone…";
    en["mp_cancel"]               = "Cancel";
    en["mp_continue"]             = "Continue";
    en["mp_disconnect_title"]     = "Disconnect %1?";
    en["mp_disconnect_body"]      = "This may drop the app's control link if it is this PC.";
    en["mp_switch_title"]         = "Switch to %1?";
    en["mp_switch_warning"]       = "Two devices are already connected. Connecting will disconnect the device you select below.";
    en["mp_replace_prompt"]       = "Choose the device to disconnect:";
    en["mp_recommended"]          = "Recommended";

    // Português (pt_BR)
    auto& pt = _strings["pt_BR"];
    pt["nav_overview"]        = "Visão Geral";
    pt["nav_noise_control"]   = "Controle de Ruído";
    pt["nav_equalizer"]       = "Equalizador";
    pt["nav_audio_features"]  = "Recursos de Áudio";
    pt["nav_device_switcher"] = "Alternar Dispositivo";
    pt["nav_settings"]        = "Configurações";

    pt["settings_eyebrow"]    = "Preferências & Detalhes";
    pt["settings_title"]      = "Configurações";
    pt["settings_subtitle"]   = "Inicialização com o sistema, idioma, versão do aplicativo e links da comunidade.";
    pt["system_preferences"]  = "Sistema & Interface";
    pt["init_with_os"]        = "Iniciar com o Sistema Operacional";
    pt["init_with_os_desc"]   = "Inicia o Sony Device Center automaticamente ao fazer login no seu computador.";
    pt["language"]            = "Idioma de Exibição";
    pt["language_desc"]       = "Selecione seu idioma preferido para a interface.";
    pt["about_app"]           = "Sobre o Aplicativo";
    pt["disclaimer"]         = "O Sony Device Center é um projeto open source independente, livre para qualquer pessoa usar, estudar e modificar. Não é afiliado, endossado nem conectado à Sony Corporation. Sony e todos os nomes de produtos são marcas de seus respectivos proprietários.";
    pt["app_version"]         = "Versão";
    pt["links_support"]       = "Comunidade & Apoio";
    pt["donate_desc"]         = "Gostando do Sony Device Center? Apoie o desenvolvimento contínuo ou confira o código-fonte.";
    pt["btn_github"]          = "GitHub";
    pt["btn_donate"]          = "Doar / Apoiar";

    pt["connected"]           = "Conectado";
    pt["disconnected"]        = "Desconectado";
    pt["battery"]             = "Bateria";
    pt["charging"]            = "Carregando";
    pt["ready"]               = "Pronto";
    pt["noise_cancelling"]    = "Cancelamento de Ruído";
    pt["ambient_sound"]       = "Som Ambiente";
    pt["noise_control_off"]   = "Desativado";
    pt["ambient_level"]       = "Nível Ambiente";
    pt["focus_on_voice"]      = "Foco na Voz";
    pt["clear_bass"]          = "Clear Bass";
    pt["active"]              = "Ativo";
    pt["connect"]             = "Conectar";
    pt["available"]           = "Disponível";
    pt["paired"]              = "Emparelhado";

    pt["mp_headphone_section"]    = "Neste fone de ouvido";
    pt["mp_pc_section"]           = "Emparelhado com este computador";
    pt["mp_connected_count"]      = "%1 de 2 conectados";
    pt["mp_refresh"]              = "Atualizar";
    pt["mp_status_playing"]       = "Reproduzindo";
    pt["mp_status_connected_slot"] = "Conectado · vaga %1";
    pt["mp_status_paired"]        = "Emparelhado";
    pt["mp_this_pc"]              = "Este PC";
    pt["mp_switch_playback"]      = "Reproduzir neste dispositivo";
    pt["mp_switch_to_device"]     = "Alternar para este dispositivo";
    pt["mp_disconnect"]           = "Desconectar";
    pt["mp_empty_loaded"]         = "Nenhum dispositivo salvo informado pelo fone — Atualizar";
    pt["mp_empty_loading"]        = "Lendo dispositivos do fone de ouvido…";
    pt["mp_cancel"]               = "Cancelar";
    pt["mp_continue"]             = "Continuar";
    pt["mp_disconnect_title"]     = "Desconectar %1?";
    pt["mp_disconnect_body"]      = "Isso pode interromper o link de controle do aplicativo se for este PC.";
    pt["mp_switch_title"]         = "Alternar para %1?";
    pt["mp_switch_warning"]       = "Dois dispositivos já estão conectados. A conexão desconectará o dispositivo selecionado abaixo.";
    pt["mp_replace_prompt"]       = "Escolha o dispositivo para desconectar:";
    pt["mp_recommended"]          = "Recomendado";

    // Español (es)
    auto& es = _strings["es"];
    es["nav_overview"]        = "Resumen";
    es["nav_noise_control"]   = "Control de Ruido";
    es["nav_equalizer"]       = "Ecualizador";
    es["nav_audio_features"]  = "Funciones de Audio";
    es["nav_device_switcher"] = "Cambiar Dispositivo";
    es["nav_settings"]        = "Ajustes";

    es["settings_eyebrow"]    = "Preferencias y Detalles";
    es["settings_title"]      = "Ajustes";
    es["settings_subtitle"]   = "Inicio con el sistema, idioma, versión de la aplicación y enlaces de la comunidad.";
    es["system_preferences"]  = "Sistema e Interfaz";
    es["init_with_os"]        = "Iniciar con el Sistema Operativo";
    es["init_with_os_desc"]   = "Inicia automáticamente Sony Device Center al iniciar sesión en su ordenador.";
    es["language"]            = "Idioma";
    es["language_desc"]       = "Seleccione su idioma preferido para la interfaz.";
    es["about_app"]           = "Acerca de la Aplicación";
    es["disclaimer"]         = "Sony Device Center es un proyecto de código abierto independiente, libre para que cualquiera lo use, estudie y modifique. No está afiliado, respaldado ni conectado con Sony Corporation. Sony y todos los nombres de productos son marcas de sus respectivos propietarios.";
    es["app_version"]         = "Versión";
    es["links_support"]       = "Comunidad y Soporte";
    es["donate_desc"]         = "¿Disfrutando de Sony Device Center? Apoye el desarrollo continuo o explore el código fuente.";
    es["btn_github"]          = "GitHub";
    es["btn_donate"]          = "Donar";

    es["connected"]           = "Conectado";
    es["disconnected"]        = "Desconectado";
    es["battery"]             = "Batería";
    es["charging"]            = "Cargando";
    es["ready"]               = "Listo";
    es["noise_cancelling"]    = "Cancelación de Ruido";
    es["ambient_sound"]       = "Sonido Ambiente";
    es["noise_control_off"]   = "Desactivado";
    es["ambient_level"]       = "Nivel Ambiente";
    es["focus_on_voice"]      = "Enfoque en Voz";
    es["clear_bass"]          = "Clear Bass";
    es["active"]              = "Activo";
    es["connect"]             = "Conectar";
    es["available"]           = "Disponible";
    es["paired"]              = "Emparejado";

    es["mp_headphone_section"]    = "En este auricular";
    es["mp_pc_section"]           = "Emparejado con este ordenador";
    es["mp_connected_count"]      = "%1 de 2 conectados";
    es["mp_refresh"]              = "Actualizar";
    es["mp_status_playing"]       = "Reproduciendo";
    es["mp_status_connected_slot"] = "Conectado · ranura %1";
    es["mp_status_paired"]        = "Emparejado";
    es["mp_this_pc"]              = "Este PC";
    es["mp_switch_playback"]      = "Reproducir en este dispositivo";
    es["mp_switch_to_device"]     = "Cambiar a este dispositivo";
    es["mp_disconnect"]           = "Desconectar";
    es["mp_empty_loaded"]         = "El auricular no informa de dispositivos guardados — Actualiza";
    es["mp_empty_loading"]        = "Leyendo dispositivos del auricular…";
    es["mp_cancel"]               = "Cancelar";
    es["mp_continue"]             = "Continuar";
    es["mp_disconnect_title"]     = "¿Desconectar %1?";
    es["mp_disconnect_body"]      = "Esto puede cortar el enlace de control de la aplicación si es este PC.";
    es["mp_switch_title"]         = "¿Cambiar a %1?";
    es["mp_switch_warning"]       = "Ya hay dos dispositivos conectados. Al conectar se desconectará el dispositivo que selecciones abajo.";
    es["mp_replace_prompt"]       = "Elige el dispositivo que se desconectará:";
    es["mp_recommended"]          = "Recomendado";

    // Deutsch (de)
    auto& de = _strings["de"];
    de["nav_overview"]        = "Übersicht";
    de["nav_noise_control"]   = "Geräuschkontrolle";
    de["nav_equalizer"]       = "Equalizer";
    de["nav_audio_features"]  = "Audiofunktionen";
    de["nav_device_switcher"] = "Geräte wechseln";
    de["nav_settings"]        = "Einstellungen";

    de["settings_eyebrow"]    = "Präferenzen & Details";
    de["settings_title"]      = "Einstellungen";
    de["settings_subtitle"]   = "Systemstart, Sprachauswahl, Anwendungsversion und Community-Links.";
    de["system_preferences"]  = "System & Oberfläche";
    de["init_with_os"]        = "Beim Systemstart ausführen";
    de["init_with_os_desc"]   = "Startet das Sony Device Center automatisch bei der Anmeldung am Desktop.";
    de["language"]            = "Sprache";
    de["language_desc"]       = "Wählen Sie Ihre bevorzugte Sprache für die Benutzeroberfläche.";
    de["about_app"]           = "Über die Anwendung";
    de["disclaimer"]         = "Sony Device Center ist ein unabhängiges Open-Source-Projekt, das jeder frei nutzen, untersuchen und verändern kann. Es steht in keiner Verbindung zur Sony Corporation und wird von ihr weder unterstützt noch empfohlen. Sony und alle Produktnamen sind Marken ihrer jeweiligen Inhaber.";
    de["app_version"]         = "Version";
    de["links_support"]       = "Community & Unterstützung";
    de["donate_desc"]         = "Gefällt Ihnen Sony Device Center? Unterstützen Sie die Weiterentwicklung oder besuchen Sie das Repository.";
    de["btn_github"]          = "GitHub";
    de["btn_donate"]          = "Spenden";

    de["connected"]           = "Verbunden";
    de["disconnected"]        = "Getrennt";
    de["battery"]             = "Akku";
    de["charging"]            = "Lädt";
    de["ready"]               = "Bereit";
    de["noise_cancelling"]    = "Geräuschminimierung";
    de["ambient_sound"]       = "Umgebungsklang";
    de["noise_control_off"]   = "Aus";
    de["ambient_level"]       = "Umgebungspegel";
    de["focus_on_voice"]      = "Fokus auf Stimme";
    de["clear_bass"]          = "Clear Bass";
    de["active"]              = "Aktiv";
    de["connect"]             = "Verbinden";
    de["available"]           = "Verfügbar";
    de["paired"]              = "Gekoppelt";

    de["mp_headphone_section"]    = "Auf diesem Kopfhörer";
    de["mp_pc_section"]           = "Mit diesem Computer gekoppelt";
    de["mp_connected_count"]      = "%1 von 2 verbunden";
    de["mp_refresh"]              = "Aktualisieren";
    de["mp_status_playing"]       = "Wiedergabe läuft";
    de["mp_status_connected_slot"] = "Verbunden · Platz %1";
    de["mp_status_paired"]        = "Gekoppelt";
    de["mp_this_pc"]              = "Dieser PC";
    de["mp_switch_playback"]      = "Wiedergabe hierhin wechseln";
    de["mp_switch_to_device"]     = "Zu diesem Gerät wechseln";
    de["mp_disconnect"]           = "Trennen";
    de["mp_empty_loaded"]         = "Keine gespeicherten Geräte vom Kopfhörer gemeldet — Aktualisieren";
    de["mp_empty_loading"]        = "Geräte werden vom Kopfhörer gelesen…";
    de["mp_cancel"]               = "Abbrechen";
    de["mp_continue"]             = "Weiter";
    de["mp_disconnect_title"]     = "%1 trennen?";
    de["mp_disconnect_body"]      = "Dadurch kann die Steuerungsverbindung der App gekappt werden, wenn es dieser PC ist.";
    de["mp_switch_title"]         = "Zu %1 wechseln?";
    de["mp_switch_warning"]       = "Zwei Geräte sind bereits verbunden. Beim Verbinden wird das unten ausgewählte Gerät getrennt.";
    de["mp_replace_prompt"]       = "Wählen Sie das zu trennende Gerät:";
    de["mp_recommended"]          = "Empfohlen";

    // Français (fr)
    auto& fr = _strings["fr"];
    fr["nav_overview"]        = "Aperçu";
    fr["nav_noise_control"]   = "Contrôle du Bruit";
    fr["nav_equalizer"]       = "Égaliseur";
    fr["nav_audio_features"]  = "Fonctions Audio";
    fr["nav_device_switcher"] = "Changer d'Appareil";
    fr["nav_settings"]        = "Paramètres";

    fr["settings_eyebrow"]    = "Préférences & Détails";
    fr["settings_title"]      = "Paramètres";
    fr["settings_subtitle"]   = "Démarrage système, langue, version de l'application et liens communautaires.";
    fr["system_preferences"]  = "Système & Interface";
    fr["init_with_os"]        = "Lancer au Démarrage du Système";
    fr["init_with_os_desc"]   = "Lance automatiquement Sony Device Center lors de la connexion à votre session.";
    fr["language"]            = "Langue d'Affichage";
    fr["language_desc"]       = "Sélectionnez votre langue préférée pour l'interface utilisateur.";
    fr["about_app"]           = "À propos de l'application";
    fr["disclaimer"]         = "Sony Device Center est un projet open source indépendant, que chacun est libre d'utiliser, d'étudier et de modifier. Il n'est ni affilié à Sony Corporation, ni approuvé ni soutenu par elle. Sony et tous les noms de produits sont des marques de leurs propriétaires respectifs.";
    fr["app_version"]         = "Version";
    fr["links_support"]       = "Communauté & Soutien";
    fr["donate_desc"]         = "Vous appréciez Sony Device Center ? Soutenez le développement continu ou consultez le code source.";
    fr["btn_github"]          = "GitHub";
    fr["btn_donate"]          = "Faire un don";

    fr["connected"]           = "Connecté";
    fr["disconnected"]        = "Déconnecté";
    fr["battery"]             = "Batterie";
    fr["charging"]            = "En charge";
    fr["ready"]               = "Prêt";
    fr["noise_cancelling"]    = "Réduction de bruit";
    fr["ambient_sound"]       = "Bruit ambiant";
    fr["noise_control_off"]   = "Désactivé";
    fr["ambient_level"]       = "Niveau ambiant";
    fr["focus_on_voice"]      = "Priorité à la voix";
    fr["clear_bass"]          = "Clear Bass";
    fr["active"]              = "Actif";
    fr["connect"]             = "Connecter";
    fr["available"]           = "Disponible";
    fr["paired"]              = "Associé";

    fr["mp_headphone_section"]    = "Sur ce casque";
    fr["mp_pc_section"]           = "Associé à cet ordinateur";
    fr["mp_connected_count"]      = "%1 sur 2 connectés";
    fr["mp_refresh"]              = "Actualiser";
    fr["mp_status_playing"]       = "Lecture en cours";
    fr["mp_status_connected_slot"] = "Connecté · emplacement %1";
    fr["mp_status_paired"]        = "Associé";
    fr["mp_this_pc"]              = "Ce PC";
    fr["mp_switch_playback"]      = "Lire sur cet appareil";
    fr["mp_switch_to_device"]     = "Basculer vers cet appareil";
    fr["mp_disconnect"]           = "Déconnecter";
    fr["mp_empty_loaded"]         = "Aucun appareil enregistré signalé par le casque — Actualisez";
    fr["mp_empty_loading"]        = "Lecture des appareils depuis le casque…";
    fr["mp_cancel"]               = "Annuler";
    fr["mp_continue"]             = "Continuer";
    fr["mp_disconnect_title"]     = "Déconnecter %1 ?";
    fr["mp_disconnect_body"]      = "Cela peut couper la liaison de contrôle de l'application s'il s'agit de ce PC.";
    fr["mp_switch_title"]         = "Basculer vers %1 ?";
    fr["mp_switch_warning"]       = "Deux appareils sont déjà connectés. La connexion déconnectera l'appareil sélectionné ci-dessous.";
    fr["mp_replace_prompt"]       = "Choisissez l'appareil à déconnecter :";
    fr["mp_recommended"]          = "Recommandé";

    // 日本語 (ja)
    auto& ja = _strings["ja"];
    ja["nav_overview"]        = "概要";
    ja["nav_noise_control"]   = "ノイズコントロール";
    ja["nav_equalizer"]       = "イコライザー";
    ja["nav_audio_features"]  = "オーディオ機能";
    ja["nav_device_switcher"] = "デバイス切り替え";
    ja["nav_settings"]        = "設定";

    ja["settings_eyebrow"]    = "設定と情報";
    ja["settings_title"]      = "設定";
    ja["settings_subtitle"]   = "OS自動起動、言語設定、アプリのバージョン、コミュニティリンク。";
    ja["system_preferences"]  = "システムとインターフェース";
    ja["init_with_os"]        = "OS起動時に自動開始";
    ja["init_with_os_desc"]   = "ログイン時にSony Device Centerを自動的に起動します。";
    ja["language"]            = "表示言語";
    ja["language_desc"]       = "UIの表示言語を選択します。";
    ja["about_app"]           = "アプリについて";
    ja["disclaimer"]         = "Sony Device Center は独立したオープンソースプロジェクトであり、誰でも自由に使用・研究・改変できます。ソニー株式会社とは提携しておらず、承認や支援も受けていません。Sony および各製品名は各権利者の商標です。";
    ja["app_version"]         = "バージョン";
    ja["links_support"]       = "コミュニティと支援";
    ja["donate_desc"]         = "Sony Device Centerを気に入っていただけましたら、開発のご支援やリポジトリの確認をお願いします。";
    ja["btn_github"]          = "GitHub";
    ja["btn_donate"]          = "支援・寄付";

    ja["connected"]           = "接続済み";
    ja["disconnected"]        = "未接続";
    ja["battery"]             = "バッテリー";
    ja["charging"]            = "充電中";
    ja["ready"]               = "準備完了";
    ja["noise_cancelling"]    = "ノイズキャンセリング";
    ja["ambient_sound"]       = "外音取り込み (アンビエント)";
    ja["noise_control_off"]   = "オフ";
    ja["ambient_level"]       = "外音取り込みレベル";
    ja["focus_on_voice"]      = "ボイスフォーカス";
    ja["clear_bass"]          = "クリアベース";
    ja["active"]              = "接続中";
    ja["connect"]             = "接続";
    ja["available"]           = "利用可能";
    ja["paired"]              = "ペアリング済み";

    ja["mp_headphone_section"]    = "このヘッドホンに保存済み";
    ja["mp_pc_section"]           = "このコンピューターとペアリング済み";
    ja["mp_connected_count"]      = "2台中%1台接続中";
    ja["mp_refresh"]              = "更新";
    ja["mp_status_playing"]       = "再生中";
    ja["mp_status_connected_slot"] = "接続済み · スロット%1";
    ja["mp_status_paired"]        = "ペアリング済み";
    ja["mp_this_pc"]              = "このPC";
    ja["mp_switch_playback"]      = "このデバイスで再生";
    ja["mp_switch_to_device"]     = "このデバイスに切り替え";
    ja["mp_disconnect"]           = "切断";
    ja["mp_empty_loaded"]         = "ヘッドホンから保存済みデバイスが報告されていません — 更新してください";
    ja["mp_empty_loading"]        = "ヘッドホンからデバイスを読み取っています…";
    ja["mp_cancel"]               = "キャンセル";
    ja["mp_continue"]             = "続行";
    ja["mp_disconnect_title"]     = "%1を切断しますか？";
    ja["mp_disconnect_body"]      = "このPCの場合、アプリの制御リンクが切断される可能性があります。";
    ja["mp_switch_title"]         = "%1に切り替えますか？";
    ja["mp_switch_warning"]       = "すでに2台のデバイスが接続されています。接続すると、下で選択したデバイスが切断されます。";
    ja["mp_replace_prompt"]       = "切断するデバイスを選択:";
    ja["mp_recommended"]          = "おすすめ";
}

} // namespace sony::devicecenter
