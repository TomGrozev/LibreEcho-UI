#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define main radiod_program_main
#include "../src/adapter/radiod.c"
#undef main

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        return 1; \
    } \
} while (0)

int main(void)
{
    char url[256];
    char response[512];
    const char request_with_url[] =
        "{\"url\":\"/music/one\\\"two\\\\backslash.mp3\"}";

    CHECK(json_string_field(request_with_url, "url", url, sizeof(url)) == 0);
    CHECK(!strcmp(url, "/music/one\"two\\backslash.mp3"));

    /*
     * The status document must publish the Opus capability so the HTTP layer
     * can gate an Opus launch before it happens.  Whatever this build's value
     * is, the field has to be present and boolean.
     */
    build_status_json(response, sizeof(response));
    CHECK(strstr(response, "\"opus\":true") != NULL ||
          strstr(response, "\"opus\":false") != NULL);

    {
        /* UI#548: XML in StreamTitle shows Artist - Title, never markup. */
        char got[TITLE_MAX + 8], md[1500];
        int fds[2];
        ssize_t n;
        const char *xml = "StreamTitle='<?xml version=\"1.0\"?><RadioInfo><Table><DB_ALBUM_NAME>x</DB_ALBUM_NAME>"
            "<DB_DALET_ARTIST_NAME>Tom &amp; Jerry</DB_DALET_ARTIST_NAME><DB_DALET_TITLE_NAME>Caf&#233; &#x263A; it&apos;s</DB_DALET_TITLE_NAME>"
            "<DB_RADIO_NAME>Radio</DB_RADIO_NAME></Table><AnimadorInfo><SHOW_NAME>Morning Show</SHOW_NAME></AnimadorInfo></RadioInfo>';StreamUrl='http://x/y';";
        const char *show = "StreamTitle='<RadioInfo><Table></Table><AnimadorInfo><SHOW_NAME>Wilson &lt;Honrado&gt;</SHOW_NAME></AnimadorInfo></RadioInfo>';";
        const char *none = "StreamTitle='<RadioInfo><Table><DB_FK_SITE_ID>1</DB_FK_SITE_ID></Table></RadioInfo>';";
        const char *plain = "StreamTitle='Artist - Track';";
        const char *tests[4] = { xml, show, none, plain };
        const char *want[4] = { "TTom & Jerry - Caf\xc3\xa9 \xe2\x98\xba it's\n", "TWilson <Honrado>\n", "T\n", "TArtist - Track\n" };
        int k;

        CHECK(pipe(fds) == 0);
        meta_out = fds[1];
        for (k = 0; k < 4; ++k) {
            metadata_block(tests[k], strlen(tests[k]));
            n = read(fds[0], got, sizeof(got) - 1);
            CHECK(n > 0);
            got[n] = '\0';
            CHECK(!strcmp(got, want[k]));
        }
        /* a long real-world sized block: still no markup and bounded */
        memset(md, 'a', sizeof(md));
        memcpy(md, "StreamTitle='<RadioInfo><Table><DB_FK_SITE_ID>", 46);
        memcpy(md + 1400, "</DB_FK_SITE_ID></Table></RadioInfo>';", 38);
        metadata_block(md, 1438);
        n = read(fds[0], got, sizeof(got) - 1);
        CHECK(n == 2 && got[0] == 'T' && got[1] == '\n');
        meta_out = -1;
        close(fds[0]);
        close(fds[1]);
    }

    puts("radiod escaped URL parsing and status Opus capability: ok");
    return 0;
}
