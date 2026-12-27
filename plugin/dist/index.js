const manifest = { name: "Decky Lite" };
const API_VERSION = 2;
const internalAPIConnection =
    window.__DECKY_SECRET_INTERNALS_DO_NOT_USE_OR_YOU_WILL_BE_FIRED_deckyLoaderAPIInit;

if (!internalAPIConnection) {
    throw new Error("[@decky/api]: Decky Loader API not initialized.");
}

let api;
try {
    api = internalAPIConnection.connect(API_VERSION, manifest.name);
} catch {
    api = internalAPIConnection.connect(1, manifest.name);
}

const callable = api.callable;
const toaster = api.toaster;
const definePlugin = (fn) => (...args) => fn(...args);

const getStatus = callable("get_status");
const installService = callable("install_service");
const updateSettings = callable("update_settings");
const getManagedGames = callable("get_managed_games");
const saveManagedGame = callable("save_managed_game");
const setGameMode = callable("set_game_mode");
const removeManagedGame = callable("remove_managed_game");
const dismissNotice = callable("dismiss_notice");
const listInstalledGames = callable("list_installed_games");

const h = SP_REACT.createElement;

// ---------- Estado compartilhado entre Menu de Contexto (Start) e Painel QAM ----------

const store = {
    wrapperPath: "/home/deck/.local/bin/steam-lite-run",
    managed: {}, // { [appidStr]: { appid, name, is_shortcut, source, orig_opts } }
    listeners: new Set(),
};

function notifyStore() {
    for (const fn of store.listeners) {
        try {
            fn();
        } catch {
            // ignore
        }
    }
}

async function syncManagedFromBackend() {
    try {
        const res = await getManagedGames();
        if (res && typeof res === "object") {
            if (res.wrapper_path) store.wrapperPath = res.wrapper_path;
            store.managed = res.games && typeof res.games === "object" ? { ...res.games } : {};
            notifyStore();
        }
    } catch {
        // ignore
    }
}

// ---------- Helpers de SteamClient / LaunchOptions ----------

function isAppShortcut(appid) {
    const num = Number(appid);
    const ov = window.appStore?.GetAppOverviewByAppID?.(num);
    if (ov) {
        if (ov.app_type === 1073741824) return true;
        if (typeof ov.BIsShortcut === "function") {
            try {
                return Boolean(ov.BIsShortcut());
            } catch {
                // fallback abaixo
            }
        }
        return false;
    }
    return num >= 2147483648;
}

function getAppDisplayName(appid, fallbackName) {
    const num = Number(appid);
    const ov = window.appStore?.GetAppOverviewByAppID?.(num);
    if (ov && ov.display_name) return String(ov.display_name);
    return fallbackName || `App ${num}`;
}

function readAppDetailsOnce(appid) {
    return new Promise((resolve) => {
        const num = Number(appid);
        const apps = window.SteamClient?.Apps;
        if (!apps || typeof apps.RegisterForAppDetails !== "function") {
            resolve(null);
            return;
        }
        let done = false;
        let reg = null;
        const timer = setTimeout(() => {
            if (!done) {
                done = true;
                try {
                    reg?.unregister?.();
                } catch {
                    // ignore
                }
                resolve(null);
            }
        }, 2500);

        const finish = (details) => {
            if (done) return;
            done = true;
            clearTimeout(timer);
            try {
                reg?.unregister?.();
            } catch {
                // ignore
            }
            resolve(details || null);
        };

        try {
            reg = apps.RegisterForAppDetails(num, (details) => {
                finish(details);
            });
            if (done && reg) {
                try {
                    reg.unregister();
                } catch {
                    // ignore
                }
            }
        } catch {
            finish(null);
        }
    });
}

function writeLaunchOptions(appid, isShortcut, nextOpts) {
    const num = Number(appid);
    const apps = window.SteamClient?.Apps;
    if (!apps) {
        throw new Error("SteamClient.Apps indisponível.");
    }
    if (isShortcut && typeof apps.SetShortcutLaunchOptions === "function") {
        apps.SetShortcutLaunchOptions(num, nextOpts);
    } else if (typeof apps.SetAppLaunchOptions === "function") {
        apps.SetAppLaunchOptions(num, nextOpts);
    } else {
        throw new Error("API de opções de lançamento indisponível neste cliente Steam.");
    }
}

function hasLiteWrapper(opts) {
    return typeof opts === "string" && opts.includes("steam-lite-run");
}

function injectLiteWrapper(origOpts, wrapperPath) {
    const trimmed = String(origOpts || "").trim();
    if (hasLiteWrapper(trimmed)) return trimmed;
    if (!trimmed) return `${wrapperPath} %command%`;
    if (trimmed.includes("%command%")) {
        return trimmed.replace("%command%", `${wrapperPath} %command%`);
    }
    return `${wrapperPath} %command% ${trimmed}`;
}

function stripLiteWrapper(currentOpts, savedOrigOpts, wrapperPath) {
    const cur = String(currentOpts || "").trim();
    const orig = String(savedOrigOpts || "").trim();
    if (!hasLiteWrapper(cur)) return cur;

    // Se o usuário não alterou as opções depois de adicionar, restaura exatamente o original
    if (cur === injectLiteWrapper(orig, wrapperPath)) {
        return orig;
    }

    // Caso o usuário tenha editado opções extras depois, remove apenas o wrapper preservando as edições
    let cleaned = cur.replace(/(?:"[^"]*steam-lite-run"|'[^']*steam-lite-run'|\S*steam-lite-run)\s*/g, "").trim();
    if (!orig.includes("%command%")) {
        if (cleaned === "%command%") {
            cleaned = "";
        } else if (cleaned.startsWith("%command% ")) {
            cleaned = cleaned.slice("%command% ".length).trim();
        }
    }
    return cleaned;
}

async function addGameToLite(appid, meta = {}) {
    const key = String(appid);
    const isShortcut = meta.is_shortcut !== undefined ? Boolean(meta.is_shortcut) : isAppShortcut(appid);
    const name = getAppDisplayName(appid, meta.name);
    const details = await readAppDetailsOnce(appid);

    const exe = String(details?.strShortcutExe || "");
    const currentOpts = isShortcut
        ? String(details?.strShortcutLaunchOptions ?? details?.strLaunchOptions ?? "")
        : String(details?.strLaunchOptions ?? "");

    if (exe.toLowerCase().includes("kytyps5-run") || exe.toLowerCase().includes("kytyps5-native")) {
        toaster.toast({
            title: "Decky Lite",
            body: `${name} já usa o KytyPS5-Native (que fecha a Steam nativamente).`,
        });
        return false;
    }

    const origOpts = hasLiteWrapper(currentOpts)
        ? (store.managed[key]?.orig_opts ?? "")
        : currentOpts;
    const nextOpts = injectLiteWrapper(origOpts, store.wrapperPath);

    writeLaunchOptions(appid, isShortcut, nextOpts);

    const source = meta.source || (isShortcut ? "Não-Steam" : "Steam");
    const defaultMode = meta.mode || (isShortcut ? "full" : "hybrid");
    const res = await saveManagedGame(key, name, isShortcut, source, origOpts, defaultMode);
    store.managed[key] = (res && res.game) || {
        appid: key,
        name,
        is_shortcut: isShortcut,
        source,
        orig_opts: origOpts,
        mode: defaultMode,
    };
    notifyStore();

    const modeLabel =
        defaultMode === "hybrid"
            ? "Modo Híbrido (Steam/GreenVapor OK)"
            : "Modo Completo (fecha Steam)";
    toaster.toast({
        title: "Decky Lite",
        body: `"${name}" adicionado — ${modeLabel}.`,
    });
    return true;
}

async function removeGameFromLite(appid, meta = {}) {
    const key = String(appid);
    const saved = store.managed[key];
    const isShortcut =
        meta.is_shortcut !== undefined
            ? Boolean(meta.is_shortcut)
            : saved?.is_shortcut !== undefined
            ? Boolean(saved.is_shortcut)
            : isAppShortcut(appid);
    const name = getAppDisplayName(appid, meta.name || saved?.name);
    const details = await readAppDetailsOnce(appid);

    const currentOpts = isShortcut
        ? String(details?.strShortcutLaunchOptions ?? details?.strLaunchOptions ?? "")
        : String(details?.strLaunchOptions ?? "");

    if (hasLiteWrapper(currentOpts)) {
        const restored = stripLiteWrapper(currentOpts, saved?.orig_opts || "", store.wrapperPath);
        writeLaunchOptions(appid, isShortcut, restored);
    }

    await removeManagedGame(key);
    delete store.managed[key];
    notifyStore();

    toaster.toast({
        title: "Decky Lite",
        body: `"${name}" removido do Decky Lite.`,
    });
    return true;
}

async function toggleGameLite(appid) {
    const key = String(appid);
    try {
        if (store.managed[key]) {
            await removeGameFromLite(appid);
        } else {
            await addGameToLite(appid);
        }
    } catch (err) {
        toaster.toast({
            title: "Decky Lite — Erro",
            body: String(err),
        });
    }
}

// ---------- Patch do Menu de Contexto do Jogo (botão Start / Options na biblioteca) ----------

const MENU_ITEM_KEY = "decky-lite-toggle";

function spliceLiteMenuItem(children, appid) {
    if (!Array.isArray(children) || !appid) return;
    const propertiesIdx = children.findIndex((item) =>
        DFL.findInReactTree(
            item,
            (x) => x?.onSelected && x.onSelected.toString().includes("AppProperties")
        )
    );
    // Ignora submenus (como "Gerenciar") que não possuem "Propriedades..."
    if (propertiesIdx === -1) return;

    const isAdded = Boolean(store.managed[String(appid)]);
    children.splice(
        propertiesIdx,
        0,
        h(
            DFL.MenuItem,
            {
                key: MENU_ITEM_KEY,
                onSelected: () => {
                    toggleGameLite(appid);
                },
            },
            isAdded ? "Remover do Decky Lite" : "Adicionar ao Decky Lite"
        )
    );
}

function isOpeningAppContextMenu(items) {
    if (!Array.isArray(items) || !items.length) return false;
    return Boolean(
        DFL.findInReactTree(
            items,
            (x) => x?.props?.onSelected && x.props.onSelected.toString().includes("launchSource")
        )
    );
}

function removeDuplicateMenuItem(items) {
    if (!Array.isArray(items)) return;
    const idx = items.findIndex((x) => x?.key === MENU_ITEM_KEY);
    if (idx !== -1) items.splice(idx, 1);
}

function resolveMenuAppId(menuItems, fallbackAppid) {
    let appid = fallbackAppid;
    const parentOverview = menuItems.find(
        (x) => x?._owner?.pendingProps?.overview?.appid && x._owner.pendingProps.overview.appid !== appid
    );
    if (parentOverview) {
        appid = parentOverview._owner.pendingProps.overview.appid;
    }
    if (appid === fallbackAppid) {
        const foundApp = DFL.findInTree(menuItems, (x) => x?.app?.appid, {
            walkable: ["props", "children"],
        });
        if (foundApp) {
            appid = foundApp.app.appid;
        }
    }
    return appid;
}

function patchLibraryContextMenu() {
    if (typeof DFL.findVar !== "function" || typeof DFL.afterPatch !== "function") {
        return { unpatch: () => {} };
    }
    const LibraryContextMenu = DFL.findVar(
        (v) =>
            v?.prototype?.AddToNewCollection &&
            v?.prototype?.AddToFavorites &&
            v?.prototype?.BuildManageSubmenu
    );
    if (!LibraryContextMenu) {
        return { unpatch: () => {} };
    }

    const patches = {
        outer: null,
        inner: null,
        innerRender: null,
        innerUpdate: null,
        unpatch() {
            try {
                this.outer?.unpatch?.();
                this.inner?.unpatch?.();
                this.innerRender?.unpatch?.();
                this.innerUpdate?.unpatch?.();
            } catch {
                // ignore
            }
        },
    };

    patches.outer = DFL.afterPatch(LibraryContextMenu.prototype, "render", (_, component) => {
        if (!component) return component;
        let appid = 0;
        if (component._owner?.pendingProps?.overview?.appid) {
            appid = component._owner.pendingProps.overview.appid;
        } else {
            const foundApp = DFL.findInTree(component.props?.children, (x) => x?.app?.appid, {
                walkable: ["props", "children"],
            });
            if (foundApp) appid = foundApp.app.appid;
        }

        if (!patches.inner) {
            patches.inner = DFL.afterPatch(component, "type", (_2, ret) => {
                if (!ret?.type?.prototype) return ret;
                if (!patches.innerRender) {
                    patches.innerRender = DFL.afterPatch(ret.type.prototype, "render", (_3, ret2) => {
                        const menuItems = ret2?.props?.children?.[0];
                        if (!isOpeningAppContextMenu(menuItems)) return ret2;
                        try {
                            removeDuplicateMenuItem(menuItems);
                            const resolved = resolveMenuAppId(menuItems, appid);
                            spliceLiteMenuItem(menuItems, resolved);
                        } catch {
                            // ignore
                        }
                        return ret2;
                    });
                }
                if (!patches.innerUpdate) {
                    patches.innerUpdate = DFL.afterPatch(
                        ret.type.prototype,
                        "shouldComponentUpdate",
                        ([nextProps], shouldUpdate) => {
                            try {
                                removeDuplicateMenuItem(nextProps?.children);
                                if (shouldUpdate === true && Array.isArray(nextProps?.children)) {
                                    const resolved = resolveMenuAppId(nextProps.children, appid);
                                    spliceLiteMenuItem(nextProps.children, resolved);
                                }
                            } catch {
                                // ignore
                            }
                            return shouldUpdate;
                        }
                    );
                }
                return ret;
            });
        } else if (Array.isArray(component.props?.children)) {
            try {
                removeDuplicateMenuItem(component.props.children);
                spliceLiteMenuItem(component.props.children, appid);
            } catch {
                // ignore
            }
        }
        return component;
    });

    return patches;
}

// ---------- Componentes do Painel QAM (Home + A) ----------

function BoltIcon() {
    return h(
        "svg",
        { width: 18, height: 18, viewBox: "0 0 24 24", fill: "currentColor" },
        h("path", { d: "M13 2L3 14h7l-1 8 10-12h-7l1-8z" })
    );
}

function StatusBadge({ ok, text }) {
    return h(
        "div",
        {
            style: {
                display: "flex",
                alignItems: "center",
                gap: "8px",
                fontSize: "13px",
                fontWeight: 600,
                color: ok ? "#5ce68a" : "#ff7b7b",
                marginBottom: "6px",
            },
        },
        h("span", {
            style: {
                width: "9px",
                height: "9px",
                borderRadius: "50%",
                backgroundColor: ok ? "#5ce68a" : "#ff7b7b",
                display: "inline-block",
                flexShrink: 0,
            },
        }),
        h("span", null, text)
    );
}

function Content() {
    const [status, setStatus] = SP_REACT.useState(null);
    const [installedGames, setInstalledGames] = SP_REACT.useState([]);
    const [managedMap, setManagedMap] = SP_REACT.useState(() => ({ ...store.managed }));
    const [loading, setLoading] = SP_REACT.useState(true);
    const [installing, setInstalling] = SP_REACT.useState(false);
    const [busyAppId, setBusyAppId] = SP_REACT.useState(null);
    const [showPicker, setShowPicker] = SP_REACT.useState(false);
    const [search, setSearch] = SP_REACT.useState("");

    const refreshAll = SP_REACT.useCallback(async () => {
        setLoading(true);
        try {
            const [st, mg, games] = await Promise.all([
                getStatus(),
                getManagedGames(),
                listInstalledGames(),
            ]);
            setStatus(st || null);
            if (mg && typeof mg === "object") {
                if (mg.wrapper_path) store.wrapperPath = mg.wrapper_path;
                store.managed = mg.games && typeof mg.games === "object" ? { ...mg.games } : {};
                setManagedMap({ ...store.managed });
            }
            setInstalledGames(Array.isArray(games) ? games : []);
        } catch (err) {
            toaster.toast({
                title: "Decky Lite",
                body: "Erro ao carregar estado: " + String(err),
            });
        } finally {
            setLoading(false);
        }
    }, []);

    SP_REACT.useEffect(() => {
        const onStoreChange = () => setManagedMap({ ...store.managed });
        store.listeners.add(onStoreChange);
        refreshAll();
        return () => {
            store.listeners.delete(onStoreChange);
        };
    }, [refreshAll]);

    const onAdd = async (game) => {
        setBusyAppId(game.appid);
        try {
            await addGameToLite(game.appid, game);
            await refreshAll();
        } catch (err) {
            toaster.toast({ title: "Erro ao adicionar", body: String(err) });
        } finally {
            setBusyAppId(null);
        }
    };

    const onRemove = async (game) => {
        setBusyAppId(game.appid);
        try {
            await removeGameFromLite(game.appid, game);
            await refreshAll();
        } catch (err) {
            toaster.toast({ title: "Erro ao remover", body: String(err) });
        } finally {
            setBusyAppId(null);
        }
    };

    const onSwitchMode = async (game) => {
        const nextMode = game.mode === "hybrid" ? "full" : "hybrid";
        setBusyAppId(game.appid);
        try {
            const res = await setGameMode(game.appid, nextMode);
            if (res && res.ok && res.game) {
                store.managed[game.appid] = res.game;
                notifyStore();
                toaster.toast({
                    title: "Decky Lite",
                    body: `"${game.name}" alterado para ${
                        nextMode === "hybrid" ? "Modo Híbrido (Steam ativa)" : "Modo Completo (fecha Steam)"
                    }.`,
                });
            }
            await refreshAll();
        } catch (err) {
            toaster.toast({ title: "Erro ao alterar modo", body: String(err) });
        } finally {
            setBusyAppId(null);
        }
    };

    const onInstallService = async () => {
        setInstalling(true);
        try {
            toaster.toast({
                title: "Decky Lite",
                body: "Baixando e instalando serviço do GitHub...",
            });
            const res = await installService();
            if (res && res.ok) {
                toaster.toast({
                    title: "Decky Lite",
                    body: `Serviço v${res.version || ""} instalado com sucesso!${
                        res.compiled_locally ? " (compilado localmente)" : ""
                    }`,
                });
            } else {
                toaster.toast({
                    title: "Decky Lite — Erro",
                    body: (res && res.error) || "Falha ao instalar serviço.",
                });
            }
            await refreshAll();
        } catch (err) {
            toaster.toast({ title: "Decky Lite — Erro", body: String(err) });
        } finally {
            setInstalling(false);
        }
    };

    const onChangeSettings = async (
        nextDisableDecky,
        nextKeepMango,
        nextCloseDiscord,
        nextCloseBrowsers
    ) => {
        try {
            await updateSettings(nextDisableDecky, nextKeepMango, nextCloseDiscord, nextCloseBrowsers);
            const st = await getStatus();
            setStatus(st || null);
        } catch (err) {
            toaster.toast({ title: "Erro ao salvar", body: String(err) });
        }
    };

    const managedList = Object.values(managedMap).sort((a, b) =>
        String(a.name || "").localeCompare(String(b.name || ""))
    );

    const query = search.trim().toLowerCase();
    const availableToAdd = installedGames.filter((g) => {
        if (managedMap[g.appid]) return false;
        if (g.is_kyty) return false;
        if (query && !g.name.toLowerCase().includes(query) && !g.source.toLowerCase().includes(query)) {
            return false;
        }
        return true;
    });

    // ---- Seção 1: Status do Serviço & RAM ----
    const statusRows = [];
    if (!status) {
        statusRows.push(
            h(
                DFL.PanelSectionRow,
                { key: "loading" },
                h("div", { style: { fontSize: "12px", opacity: 0.8 } }, "Verificando serviço...")
            )
        );
    } else {
        const verTag = status.runtime_version ? `v${status.runtime_version}` : `v${status.plugin_version || "0.4.0"}`;
        const readyText = !status.service_ready
            ? "Serviço não instalado"
            : status.service_outdated
            ? `Atualização disponível (${status.runtime_version} → ${status.plugin_version})`
            : `Serviço pronto (${verTag})`;

        const detailsLines = [
            `RAM atual: ${status.used_mb} / ${status.total_mb} MB`,
            `Steam: ~${status.steam_mb} MB  |  Decky: ~${status.decky_mb} MB`,
        ];
        if (status.discord_mb > 0) {
            detailsLines.push(`Discord / Vesktop: ~${status.discord_mb} MB`);
        }
        detailsLines.push(`Economia estimada: ~${status.reclaimable_mb} MB`);
        if (status.greenvapor_detected) {
            detailsLines.push("GreenVapor: detectado e compatível");
        }

        statusRows.push(
            h(
                DFL.PanelSectionRow,
                { key: "status-card" },
                h(
                    "div",
                    { style: { padding: "4px 0" } },
                    h(StatusBadge, {
                        ok: Boolean(status.service_ready && !status.service_outdated),
                        text: readyText,
                    }),
                    h(
                        "div",
                        {
                            style: {
                                fontSize: "12px",
                                lineHeight: "1.5",
                                opacity: 0.88,
                                whiteSpace: "pre-line",
                            },
                        },
                        detailsLines.join("\n")
                    )
                )
            )
        );

        if (!status.service_ready || status.service_outdated) {
            statusRows.push(
                h(
                    DFL.PanelSectionRow,
                    { key: "install-service-btn" },
                    h(
                        DFL.ButtonItem,
                        {
                            layout: "below",
                            onClick: onInstallService,
                            disabled: installing,
                            description: !status.service_ready
                                ? "Baixa e instala automaticamente do GitHub em ~/.local/bin (sem sudo)"
                                : "Baixa a nova versão do serviço diretamente do GitHub",
                        },
                        installing
                            ? "Instalando do GitHub..."
                            : !status.service_ready
                            ? "Instalar Serviço (1 clique)"
                            : `Atualizar Serviço (v${status.plugin_version})`
                    )
                )
            );
        }

        if (!status.input_group_ok) {
            statusRows.push(
                h(
                    DFL.PanelSectionRow,
                    { key: "warn-input" },
                    h(
                        "div",
                        { style: { fontSize: "11px", color: "#ffd266" } },
                        "Aviso: usuário fora do grupo 'input'. Rode: sudo usermod -aG input $USER e reinicie."
                    )
                )
            );
        }

        if (status.last_notice && status.last_notice.message) {
            statusRows.push(
                h(
                    DFL.PanelSectionRow,
                    { key: "last-notice" },
                    h(
                        "div",
                        { style: { fontSize: "11.5px", color: "#ffd266", lineHeight: "1.4" } },
                        `Aviso: ${status.last_notice.message}`
                    )
                )
            );
            statusRows.push(
                h(
                    DFL.PanelSectionRow,
                    { key: "dismiss-notice" },
                    h(
                        DFL.ButtonItem,
                        {
                            layout: "below",
                            onClick: async () => {
                                await dismissNotice();
                                await refreshAll();
                            },
                        },
                        "Dispensar Aviso"
                    )
                )
            );
        }

        if (status.legacy_dropin) {
            statusRows.push(
                h(
                    DFL.PanelSectionRow,
                    { key: "warn-legacy" },
                    h(
                        "div",
                        { style: { fontSize: "11px", color: "#ff7b7b" } },
                        "Conflito detectado: 10-steam-lite.conf antigo ainda existe. Rode o novo install.sh para limpar."
                    )
                )
            );
        }
    }

    statusRows.push(
        h(
            DFL.PanelSectionRow,
            { key: "refresh-btn" },
            h(
                DFL.ButtonItem,
                { layout: "below", onClick: refreshAll, disabled: loading },
                loading ? "Atualizando..." : "Atualizar Status"
            )
        )
    );

    // ---- Seção 2: Jogos no Decky Lite ----
    const managedRows = [];
    if (managedList.length === 0) {
        managedRows.push(
            h(
                DFL.PanelSectionRow,
                { key: "managed-empty" },
                h(
                    "div",
                    { style: { fontSize: "12px", opacity: 0.78, lineHeight: "1.45" } },
                    "Nenhum jogo adicionado ainda.\nAperte Start em qualquer jogo na biblioteca e escolha \"Adicionar ao Decky Lite\", ou adicione abaixo."
                )
            )
        );
    } else {
        for (const game of managedList) {
            const isHybrid = game.mode !== "full";
            const modeDesc = isHybrid
                ? "Modo Híbrido (Steam/GreenVapor OK • Fecha apps em 2º plano)"
                : "Modo Completo (Fecha Steam • Home / F12 = Menu)";
            managedRows.push(
                h(
                    DFL.PanelSectionRow,
                    { key: `mg-mode-${game.appid}` },
                    h(
                        DFL.ButtonItem,
                        {
                            layout: "below",
                            label: game.name,
                            description: `${game.source || (game.is_shortcut ? "Não-Steam" : "Steam")} • ${modeDesc}`,
                            disabled: busyAppId !== null,
                            onClick: () => onSwitchMode(game),
                        },
                        isHybrid ? "Trocar p/ Modo Completo" : "Trocar p/ Modo Híbrido"
                    )
                )
            );
            managedRows.push(
                h(
                    DFL.PanelSectionRow,
                    { key: `mg-rm-${game.appid}` },
                    h(
                        DFL.ButtonItem,
                        {
                            layout: "below",
                            disabled: busyAppId !== null,
                            onClick: () => onRemove(game),
                        },
                        busyAppId === game.appid ? "Removendo..." : `Remover "${game.name}"`
                    )
                )
            );
        }
    }

    // ---- Seção 3: Adicionar Jogos pelo Painel ----
    const addRows = [
        h(
            DFL.PanelSectionRow,
            { key: "toggle-picker" },
            h(
                DFL.ButtonItem,
                {
                    layout: "below",
                    onClick: () => setShowPicker((v) => !v),
                },
                showPicker ? "Ocultar Lista de Jogos" : `Adicionar Jogo (${availableToAdd.length} disponíveis)`
            )
        ),
    ];

    if (showPicker) {
        if (DFL.TextField) {
            addRows.push(
                h(
                    DFL.PanelSectionRow,
                    { key: "search-box" },
                    h(DFL.TextField, {
                        label: "Filtrar jogos",
                        value: search,
                        onChange: (e) => setSearch(e?.target?.value ?? ""),
                    })
                )
            );
        }
        if (availableToAdd.length === 0) {
            addRows.push(
                h(
                    DFL.PanelSectionRow,
                    { key: "picker-empty" },
                    h(
                        "div",
                        { style: { fontSize: "12px", opacity: 0.75 } },
                        "Nenhum jogo disponível para adicionar."
                    )
                )
            );
        } else {
            for (const game of availableToAdd.slice(0, 40)) {
                addRows.push(
                    h(
                        DFL.PanelSectionRow,
                        { key: `add-${game.appid}` },
                        h(
                            DFL.ButtonItem,
                            {
                                layout: "below",
                                label: game.name,
                                description: game.source,
                                disabled: busyAppId !== null,
                                onClick: () => onAdd(game),
                            },
                            busyAppId === game.appid ? "Adicionando..." : "Adicionar ao Decky Lite"
                        )
                    )
                );
            }
        }
    }

    // ---- Seção 4: Configurações ----
    const cfgRows = [];
    if (status?.settings) {
        const s = status.settings;
        cfgRows.push(
            h(
                DFL.PanelSectionRow,
                { key: "cfg-discord" },
                h(DFL.ToggleField, {
                    label: "Fechar Discord / Vesktop ao jogar",
                    description: "Encerra Vesktop/Discord (+1 GB livre) em ambos os modos; Steamcord reabre ao sair",
                    checked: Boolean(s.close_discord),
                    onChange: (val) =>
                        onChangeSettings(
                            Boolean(s.disable_decky_plugins),
                            Boolean(s.keep_mangoapp),
                            val,
                            Boolean(s.close_browsers)
                        ),
                })
            )
        );
        cfgRows.push(
            h(
                DFL.PanelSectionRow,
                { key: "cfg-browsers" },
                h(DFL.ToggleField, {
                    label: "Fechar navegadores em segundo plano",
                    description: "Encerra Firefox / Chrome / Brave se estiverem abertos ao iniciar o jogo",
                    checked: Boolean(s.close_browsers),
                    onChange: (val) =>
                        onChangeSettings(
                            Boolean(s.disable_decky_plugins),
                            Boolean(s.keep_mangoapp),
                            Boolean(s.close_discord),
                            val
                        ),
                })
            )
        );
        cfgRows.push(
            h(
                DFL.PanelSectionRow,
                { key: "cfg-decky" },
                h(DFL.ToggleField, {
                    label: "Desativar plugins do Decky (Modo Completo)",
                    description: "Libera +500 MB quando a Steam é fechada (emuladores / não-Steam)",
                    checked: Boolean(s.disable_decky_plugins),
                    onChange: (val) =>
                        onChangeSettings(
                            val,
                            Boolean(s.keep_mangoapp),
                            Boolean(s.close_discord),
                            Boolean(s.close_browsers)
                        ),
                })
            )
        );
        cfgRows.push(
            h(
                DFL.PanelSectionRow,
                { key: "cfg-mango" },
                h(DFL.ToggleField, {
                    label: "Manter MangoHud no menu leve (Modo Completo)",
                    description: "Permite ligar/desligar o MangoHud pelo menu Home / F12",
                    checked: Boolean(s.keep_mangoapp),
                    onChange: (val) =>
                        onChangeSettings(
                            Boolean(s.disable_decky_plugins),
                            val,
                            Boolean(s.close_discord),
                            Boolean(s.close_browsers)
                        ),
                })
            )
        );
        cfgRows.push(
            h(
                DFL.PanelSectionRow,
                { key: "cfg-reinstall" },
                h(
                    DFL.ButtonItem,
                    {
                        layout: "below",
                        onClick: onInstallService,
                        disabled: installing,
                        description: "Baixa e atualiza os binários do serviço direto da última Release no GitHub",
                    },
                    installing ? "Atualizando do GitHub..." : "Atualizar / Reinstalar Serviço (GitHub)"
                )
            )
        );
    }

    return h(
        "div",
        null,
        h(DFL.PanelSection, { title: "Status & Memória (BC-250)" }, ...statusRows),
        h(DFL.PanelSection, { title: `Jogos no Decky Lite (${managedList.length})` }, ...managedRows),
        h(DFL.PanelSection, { title: "Adicionar pelo Painel" }, ...addRows),
        cfgRows.length ? h(DFL.PanelSection, { title: "Opções" }, ...cfgRows) : null
    );
}

var index = definePlugin(() => {
    syncManagedFromBackend();
    const menuPatch = patchLibraryContextMenu();

    return {
        name: "Decky Lite",
        title: h(
            "div",
            { className: (DFL.quickAccessMenuClasses || DFL.staticClasses || {}).Title },
            "Decky Lite"
        ),
        titleView: h(
            "div",
            { className: (DFL.quickAccessMenuClasses || DFL.staticClasses || {}).Title },
            "Decky Lite"
        ),
        content: h(Content, null),
        icon: h(BoltIcon, null),
        onDismount() {
            menuPatch?.unpatch?.();
        },
    };
});

export { index as default };
