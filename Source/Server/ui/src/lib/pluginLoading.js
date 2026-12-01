export function isStripPluginLoading(strip) {
    return Boolean(strip && !strip.hasPlugin && strip.pluginStatus === "loading");
}

export function pluginLoadingSummary(strips) {
    const list = Array.isArray(strips) ? strips : [];
    let loading = 0;
    let loaded = 0;
    for (const strip of list) {
        if (isStripPluginLoading(strip)) {
            ++loading;
        } else if (strip?.hasPlugin) {
            ++loaded;
        }
    }
    return { active: loading > 0, loading, loaded, total: loading + loaded };
}
