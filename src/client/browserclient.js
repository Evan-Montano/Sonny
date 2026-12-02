// browserclient.js
// This file contains the code for the subprocess used by the Simple Curl Wrapper
// object to call HTTP requests in a live browser due to AWS challenges.
//
// Protocol (one JSON object per line; stdout carries only protocol messages, logs go to stderr):
//   out: {type:'ready'} once the page has loaded, or {type:'startup_error', error} if the worker fails.
//   in:  {type:'request', id, url, headers}  ->  out: {type:'response', id, body} or {type:'error', id, error}
//   in:  {type:'shutdown'}                    ->  out: {type:'stopped'}, then the worker exits.
// Requests are handled one at a time, in order. The counterpart is SimpleCurlWrapper::BrowserProcess.
'use strict';

const readline = require('node:readline');
const { chromium } = require('playwright');

// Requests are issued from this page so the browser sends them from the widget origin (cookies are omitted).
const WIDGETS_URL = 'https://widgets.dukascopy.com/en/';
const NAVIGATION_TIMEOUT_MS = 30000;
// One retry after reloading the page if a navigation interrupts the request.
const MAX_REQUEST_ATTEMPTS = 2;
const ERROR_BODY_PREVIEW_CHARS = 300;

function send(message) {
    process.stdout.write(`${JSON.stringify(message)}\n`);
}

function log(message) {
    process.stderr.write(`[browserclient] ${message}\n`);
}

function isChallengePage(body) {
    const normalized = body.toLowerCase();

    return normalized.includes("verify that you're not a robot") ||
        normalized.includes('javascript is disabled');
}

/**
 * Fetch request.url from inside the page and return the body of a 2xx, non-challenge response.
 * request.headers is validated by the caller but not forwarded; the fetch always sends only Accept: *\/*.
 */
async function executeRequest(page, request) {
    let result;

    for (let attempt = 1; attempt <= MAX_REQUEST_ATTEMPTS; ++attempt) {
        try {
            result = await page.evaluate(async (url) => {
                const response = await fetch(url, {
                    method: 'GET',
                    mode: 'cors',
                    credentials: 'omit',
                    cache: 'no-store',
                    headers: {
                        Accept: '*/*'
                    }
                });

                return {
                    status: response.status,
                    statusText: response.statusText,
                    url: response.url,
                    contentType: response.headers.get('content-type'),
                    body: await response.text()
                };
            }, request.url);

            break;
        } catch (error) {
            const navigationInterrupted =
                /Execution context was destroyed|most likely because of a navigation/i
                    .test(error.message);

            if (!navigationInterrupted || attempt === MAX_REQUEST_ATTEMPTS) {
                throw new Error(
                    `Request ${request.url} failed on attempt ${attempt}; ` +
                    `page URL=${page.url()}: ${error.message}`
                );
            }

            log(
                `Navigation interrupted request ${request.url}; ` +
                `reloading widget origin and retrying`
            );

            await page.goto(WIDGETS_URL, {
                waitUntil: 'domcontentloaded',
                timeout: NAVIGATION_TIMEOUT_MS
            });
        }
    }

    if (!result) {
        throw new Error(`Request ${request.url} produced no result`);
    }

    log(
        `HTTP ${result.status} ${result.statusText}; ` +
        `content-type=${result.contentType}; url=${result.url}`
    );

    // AWS WAF answers with 202 and a challenge page. 202 is a 2xx status, so it needs its own check,
    // and fetch() does not run the challenge JavaScript, so it cannot be solved here.
    if (result.status === 202) {
        throw new Error(
            `Received HTTP 202 from ${result.url}. ` +
            `The response may require an AWS WAF challenge to run in the page. ` +
            `Body preview: ${result.body.slice(0, ERROR_BODY_PREVIEW_CHARS)}`
        );
    }

    if (result.status < 200 || result.status >= 300) {
        throw new Error(
            `HTTP ${result.status} ${result.statusText} from ${result.url}. ` +
            `Body preview: ${result.body.slice(0, ERROR_BODY_PREVIEW_CHARS)}`
        );
    }

    if (isChallengePage(result.body)) {
        throw new Error(
            'AWS WAF challenge response received instead of API data'
        );
    }

    return result.body;
}

async function main() {
    const browser = await chromium.launch({
        headless: true
    });

    try {
        const context = await browser.newContext();
        const page = await context.newPage();

        page.on('framenavigated', frame => {
            if (frame === page.mainFrame()) {
                log(`Main frame navigated to: ${frame.url()}`);
            }
        });

        page.on('requestfailed', request => {
            log(
                `Request failed: ${request.method()} ${request.url()} — ` +
                `${request.failure()?.errorText ?? 'unknown error'}`
            );
        });

        // Navigate to the final locale URL directly. The root URL redirects
        // to /en/, which can interrupt a concurrent navigation or page.evaluate.
        await page.goto(WIDGETS_URL, {
            waitUntil: 'domcontentloaded',
            timeout: NAVIGATION_TIMEOUT_MS
        });

        log(`Browser ready at ${page.url()}`);

        const input = readline.createInterface({
            input: process.stdin,
            crlfDelay: Infinity
        });

        // Do not announce readiness until the page is initialized.
        send({ type: 'ready' });

        for await (const line of input) {
            let request;

            try {
                request = JSON.parse(line);
            } catch (error) {
                send({
                    type: 'error',
                    id: null,
                    error: `Invalid request JSON: ${error.message}`
                });
                continue;
            }

            if (
                request &&
                typeof request === 'object' &&
                request.type === 'shutdown'
            ) {
                send({ type: 'stopped' });
                break;
            }

            if (
                request === null ||
                typeof request !== 'object' ||
                request.type !== 'request' ||
                !Number.isSafeInteger(request.id) ||
                typeof request.url !== 'string' ||
                typeof request.headers !== 'object' ||
                request.headers === null ||
                Array.isArray(request.headers)
            ) {
                send({
                    type: 'error',
                    id: request && typeof request === 'object'
                        ? request.id ?? null
                        : null,
                    error: 'Malformed browser request'
                });
                continue;
            }

            try {
                const body = await executeRequest(page, request);

                send({
                    type: 'response',
                    id: request.id,
                    body
                });
            } catch (error) {
                send({
                    type: 'error',
                    id: request.id,
                    error: error.message
                });
            }
        }

        input.close();
        await context.close();
    } finally {
        await browser.close();
    }
}

main().catch(error => {
    // Keep stdout reserved for the machine-readable pipe protocol.
    process.stderr.write(
        `Browser worker failed: ${error.stack || error.message}\n`
    );

    send({
        type: 'startup_error',
        error: error.message
    });

    process.exitCode = 1;
});