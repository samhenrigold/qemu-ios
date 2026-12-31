/* For a host that reaches the guest only through the agent, which makes no directories: moves the file it put at FROM,
 * mobile's, to LightTouch/ID/NAME. A host with AFC stages it there itself. */
static void stage(const char *from, const char *id, const char *name)
{
    char path[512];
    const char *root = "/var/mobile/Media/LightTouch";
    mkdir(root, 0755);
    snprintf(path, sizeof(path), "%s/%s", root, id);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/%s/%s", root, id, name);
    if (rename(from, path)) fail("cannot stage the file");
}
