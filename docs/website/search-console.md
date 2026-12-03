# Submitting tmtv.se to Google Search Console

These steps need the site owner's own Google account, so they are done by hand.
Nothing in the repository or on the server has to change for them.

## 1. Add the property

1. Open <https://search.google.com/search-console> and sign in.
2. Choose **Add property** → **Domain** and enter `tmtv.se`.
   A Domain property covers `https://tmtv.se/`, `http://`, and any subdomain.
3. Google shows a TXT record, for example `google-site-verification=…`.

## 2. Verify with DNS

1. In the DNS provider for `tmtv.se`, add a **TXT** record on the bare domain
   (`@`) with the value Google showed. Keep any existing TXT records.
2. Wait for the record to appear (`dig +short TXT tmtv.se`), then press
   **Verify** in Search Console. DNS changes can take a while to propagate;
   if verification fails, try again later.

Keep the TXT record afterwards. Removing it ends the verification.

## 3. Submit the sitemap

1. In the property, open **Sitemaps**.
2. Enter `sitemap.xml` (the full URL is `https://tmtv.se/sitemap.xml`) and
   press **Submit**. `robots.txt` already points to it.
3. The status should become **Success** with every page listed in the sitemap
   discovered.

## 4. Ask for the key pages to be indexed

Use **URL inspection** for each of these and press **Request indexing**:

- `https://tmtv.se/`
- `https://tmtv.se/docs/`
- `https://tmtv.se/releases/3-0/`

The other pages are found through the sitemap and the links between pages.

## 5. What to check later

- **Pages** (indexing report): the documentation and release pages should be
  indexed. The session viewer (`/s/…`, `/j/…`, `/viewer/`) is marked
  `noindex` and should show as *Excluded by 'noindex' tag*. That is intended:
  sessions are private and temporary.
- **Enhancements**: the home page carries `SoftwareApplication` structured
  data and the release and documentation pages carry `TechArticle` and
  `BreadcrumbList`. Errors here mean the JSON-LD needs fixing.
- **Core Web Vitals**: shows data only after enough visits from Chrome users.

To check structured data without Search Console, paste a page URL into
<https://search.google.com/test/rich-results> or <https://validator.schema.org/>.
