import { join } from 'node:path';
import { tmpdir } from 'node:os';
import { localRoute, test, expect, type Page } from './fixtures';

const screenshotDirectory =
  process.env.VIBEPOLLO_TEST_OUTPUT ||
  process.env.VIBESHINE_TEST_OUTPUT ||
  join(tmpdir(), 'vibepollo-ui-results');

type SessionPayload = Record<string, unknown>;

interface BrowserStreamFixtureOptions {
  delayTerminateMs?: number;
  failConnection?: boolean;
  includeApp?: boolean;
  rejectFullscreen?: boolean;
  runningSession?: boolean;
  sessionBitrateKbps?: number;
  offerSdp?: string;
}

async function installBrowserStreamFixtures(
  page: Page,
  options: BrowserStreamFixtureOptions = {},
): Promise<SessionPayload[]> {
  const sessions: SessionPayload[] = [];
  let sessionRunning = options.runningSession === true;

  await page.addInitScript(
    ({ rejectFullscreen }) => {
      const fullscreenCalls: string[] = [];
      Object.defineProperty(Element.prototype, 'requestFullscreen', {
        configurable: true,
        value: function requestFullscreen() {
          fullscreenCalls.push((this as HTMLElement).id || this.tagName.toLocaleLowerCase());
          return rejectFullscreen
            ? Promise.reject(new Error('Fullscreen request rejected'))
            : Promise.resolve();
        },
      });
      if (rejectFullscreen) {
        // Chromium exposes prefixed request methods alongside the standard
        // method. Remove every native path so this fixture reaches the
        // component's pseudo-fullscreen fallback deterministically.
        for (const prototype of [Element.prototype, HTMLVideoElement.prototype]) {
          for (const method of ['webkitRequestFullscreen', 'webkitRequestFullScreen']) {
            Object.defineProperty(prototype, method, { configurable: true, value: undefined });
          }
        }
        for (const method of ['webkitEnterFullscreen', 'webkitEnterFullScreen']) {
          Object.defineProperty(HTMLVideoElement.prototype, method, {
            configurable: true,
            value: undefined,
          });
        }
      }
      Object.assign(window, { __browserStreamFullscreenCalls: fullscreenCalls });
    },
    { rejectFullscreen: options.rejectFullscreen === true },
  );
  await page.addInitScript((offerSdp) => {
    const inputMessages: unknown[] = [];
    const hapticEffects: unknown[] = [];
    const gamepad = {
      axes: [0.5, 0, 0, 0],
      buttons: Array.from({ length: 18 }, (_value, index) => ({
        pressed: index === 0,
        touched: index === 0,
        value: index === 0 ? 1 : 0,
      })),
      connected: true,
      hapticActuators: [
        {
          playEffect: (_kind: string, effect: unknown) => {
            hapticEffects.push(effect);
            return Promise.resolve('complete');
          },
        },
      ],
      // Match Chromium's canonical Xbox mapping. The legacy fallback treats a
      // bare "Wireless Controller" as PlayStation, so keep the vendor token
      // explicit in this Xbox fixture.
      id: 'Xbox 360 Controller (XInput STANDARD GAMEPAD)',
      index: 0,
      mapping: 'standard',
      timestamp: 1,
    };
    Object.defineProperties(window.navigator, {
      getGamepads: { configurable: true, value: () => [gamepad] },
    });
    Object.assign(window, {
      __browserStreamGamepad: gamepad,
      __browserStreamHaptics: hapticEffects,
      __browserStreamInputs: inputMessages,
    });

    class FakeDataChannel {
      readyState = 'connecting';
      onopen: (() => void) | null = null;
      onclose: (() => void) | null = null;
      onerror: (() => void) | null = null;
      onmessage: ((event: { data: string }) => void) | null = null;
      send(payload: string): void {
        try {
          inputMessages.push(JSON.parse(payload));
        } catch {
          // The fixture only needs to observe JSON input messages.
        }
      }
      close(): void {
        this.readyState = 'closed';
        this.onclose?.();
      }
    }

    class FakePeerConnection {
      connectionState = 'new';
      onconnectionstatechange: (() => void) | null = null;
      onicecandidate: ((event: { candidate: null }) => void) | null = null;
      ontrack: ((event: unknown) => void) | null = null;
      private readonly channel = new FakeDataChannel();
      private statsCount = 0;

      addTransceiver(): { setCodecPreferences: () => void } {
        return { setCodecPreferences: () => undefined };
      }

      createDataChannel(): FakeDataChannel {
        Object.assign(window, { __browserStreamInputChannel: this.channel });
        window.setTimeout(() => {
          this.channel.readyState = 'open';
          this.channel.onopen?.();
        }, 0);
        return this.channel;
      }

      async createOffer(): Promise<RTCSessionDescriptionInit> {
        return {
          type: 'offer',
          sdp:
            offerSdp ??
            'v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=rtpmap:96 H264/90000\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\n',
        };
      }

      async setLocalDescription(): Promise<void> {}

      async setRemoteDescription(): Promise<void> {
        window.setTimeout(() => {
          this.connectionState = 'connected';
          this.onconnectionstatechange?.();
        }, 0);
      }

      getReceivers(): [] {
        return [];
      }

      async addIceCandidate(): Promise<void> {}

      async getStats(): Promise<Map<string, Record<string, unknown>>> {
        this.statsCount += 1;
        return new Map([
          [
            'video-inbound',
            {
              id: 'video-inbound',
              type: 'inbound-rtp',
              kind: 'video',
              bytesReceived: this.statsCount * 100_000,
              framesDecoded: this.statsCount * 6,
              framesReceived: this.statsCount * 6,
              framesDropped: 2,
              packetsReceived: this.statsCount * 8,
              jitter: 0.004,
              codecId: 'video-codec',
            },
          ],
          ['video-codec', { id: 'video-codec', type: 'codec', mimeType: 'video/H264' }],
          [
            'candidate-pair',
            {
              id: 'candidate-pair',
              type: 'candidate-pair',
              state: 'succeeded',
              selected: true,
              currentRoundTripTime: 0.024,
              protocol: 'udp',
            },
          ],
        ]);
      }

      close(): void {
        this.connectionState = 'closed';
        this.channel.close();
      }
    }

    class FakeEventSource {
      onerror: (() => void) | null = null;
      addEventListener(): void {}
      close(): void {}
    }

    Object.assign(window, {
      RTCPeerConnection: FakePeerConnection,
      EventSource: FakeEventSource,
    });
  }, options.offerSdp);

  await localRoute(page, '**/api/**', async (route) => {
    const request = route.request();
    const path = new URL(request.url()).pathname;
    if (!path.startsWith('/api/')) {
      await route.fallback();
      return;
    }
    let body: unknown = { status: true };
    if (path === '/api/auth/status') {
      body = { authenticated: true, login_required: false, credentials_configured: true };
    } else if (path === '/api/configLocale') {
      body = { locale: 'en' };
    } else if (path === '/api/csrf-token') {
      body = { csrf_token: 'browser-stream-test' };
    } else if (path === '/api/apps') {
      body = options.includeApp
        ? { apps: [{ index: 1, name: 'Test Game', uuid: 'browser-stream-test-app' }] }
        : { apps: [] };
    } else if (path === '/api/session/status') {
      body = { status: true, activeSessions: sessionRunning ? 1 : 0, appRunning: sessionRunning };
    } else if (path === '/api/apps/close' && request.method() === 'POST') {
      if (options.delayTerminateMs) {
        await new Promise((resolve) => setTimeout(resolve, options.delayTerminateMs));
      }
      sessionRunning = false;
      body = { status: true };
    } else if (path === '/api/webrtc/capabilities') {
      body = {
        enabled: true,
        availability: { state: 'ready' },
        codecs: {
          h264: { supported: true, hdr: false },
          hevc: { supported: false, hdr: false },
          av1: { supported: false, hdr: false },
        },
        hdr_policy: 'automatic',
        hdr_policy_allows: false,
        limits: {
          min_dimension: 64,
          max_dimension: 4096,
          min_fps: 1,
          max_fps: 240,
          min_bitrate_kbps: 0,
          max_bitrate_kbps: 500_000,
        },
      };
    } else if (path === '/api/webrtc/sessions' && request.method() === 'POST') {
      sessions.push(request.postDataJSON() as SessionPayload);
      body = options.failConnection
        ? { status: false, error: 'Browser stream fixture rejected the session.' }
        : {
            status: true,
            session: { id: 'browser-stream-test', bitrate_kbps: options.sessionBitrateKbps },
            ice_servers: [],
          };
    } else if (path.endsWith('/offer') && request.method() === 'POST') {
      body = {
        status: true,
        answer_ready: true,
        type: 'answer',
        sdp: 'v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=rtpmap:96 H264/90000\r\n',
      };
    } else if (path.endsWith('/ice')) {
      body = { candidates: [], next_since: 0 };
    } else if (path.startsWith('/api/webrtc/sessions/')) {
      body = { status: true };
    }
    await route.fulfill({ json: body });
  });

  return sessions;
}

for (const { name, requested, resolved, expectedBandwidth } of [
  { name: 'automatic mode', requested: 0, resolved: 20_000, expectedBandwidth: 20_512 },
  { name: 'an older host response', requested: 35_000, expectedBandwidth: 35_512 },
  {
    name: 'an oversized host limit',
    requested: 0,
    resolved: 2_147_483_647,
    expectedBandwidth: 2_147_483,
  },
]) {
  test(`browser stream signals video bandwidth for ${name}`, async ({ page }) => {
    const offerSdp = [
      'v=0',
      'm=video 9 UDP/TLS/RTP/SAVPF 96',
      'c=IN IP4 0.0.0.0',
      'a=rtpmap:96 H264/90000',
      'm=audio 9 UDP/TLS/RTP/SAVPF 111',
      'b=AS:128',
      '',
    ].join('\r\n');
    const sessions = await installBrowserStreamFixtures(page, {
      sessionBitrateKbps: resolved,
      offerSdp,
    });
    await page.goto('/v2/stream');
    await page.locator('#browser-stream-bitrate').fill(String(requested));
    const offerRequest = page.waitForRequest((request) => request.url().endsWith('/offer'));
    await page.getByRole('button', { name: 'Start browser stream' }).click();
    expect((await offerRequest).postDataJSON()).toEqual({
      type: 'offer',
      sdp: offerSdp.replace('a=rtpmap:96', `b=AS:${expectedBandwidth}\r\na=rtpmap:96`),
    });
    expect(sessions[0]).toMatchObject({ bitrate_kbps: requested });
    await expect(page.getByText('Connected', { exact: true })).toBeVisible();
  });
}

test('browser stream preserves a video bandwidth limit already in the offer', async ({ page }) => {
  const offerSdp = [
    'v=0',
    'm=video 9 UDP/TLS/RTP/SAVPF 96',
    'b=AS:12000',
    'a=rtpmap:96 H264/90000',
    '',
  ].join('\n');
  await installBrowserStreamFixtures(page, { sessionBitrateKbps: 20_000, offerSdp });
  await page.goto('/v2/stream');
  const offerRequest = page.waitForRequest((request) => request.url().endsWith('/offer'));
  await page.getByRole('button', { name: 'Start browser stream' }).click();
  expect((await offerRequest).postDataJSON()).toEqual({ type: 'offer', sdp: offerSdp });
  await expect(page.getByText('Connected', { exact: true })).toBeVisible();
});

for (const width of [1440, 390]) {
  test(`browser stream pacing and performance overlay remain usable at ${width}px`, async ({
    page,
  }) => {
    const sessions = await installBrowserStreamFixtures(page);
    await page.setViewportSize({ width, height: width === 390 ? 844 : 1000 });
    await page.goto('/v2/stream');

    await expect(page.getByRole('heading', { name: 'Stream settings' })).toBeVisible();
    await expect(page.locator('#browser-stream-pacing-slack')).toHaveValue('2');
    await expect(page.locator('#browser-stream-max-frame-age')).toHaveValue('1');
    await page.getByRole('button', { name: 'Smooth' }).click();
    await page.locator('#browser-stream-pacing-slack').fill('4');
    await page.locator('#browser-stream-max-frame-age').fill('3');
    await expect(page.locator('#browser-stream-max-frame-age')).toHaveValue('3');
    await expect
      .poll(() =>
        page.evaluate(() => {
          const saved = JSON.parse(localStorage.getItem('sunshine.webrtc.session_config') ?? '{}');
          return {
            mode: saved.videoPacingMode,
            slack: saved.videoPacingSlackMs,
            frames: saved.videoMaxFrameAgeFrames,
          };
        }),
      )
      .toEqual({ mode: 'smoothness', slack: 4, frames: 3 });
    await page.reload();
    await expect(page.locator('#browser-stream-pacing-slack')).toHaveValue('4');
    await expect(page.locator('#browser-stream-max-frame-age')).toHaveValue('3');
    const autoFullscreen = page.getByRole('checkbox', { name: 'Auto Fullscreen' });
    await expect(autoFullscreen).toBeChecked();
    await page.screenshot({
      path: join(screenshotDirectory, `browser-stream-${width}-expanded.png`),
      fullPage: true,
    });
    const streamToggle = page.locator('[aria-controls="browser-stream-surface"]');
    await streamToggle.click();
    await expect(streamToggle).toHaveAttribute('aria-expanded', 'false');
    await expect(page.locator('#browser-stream-surface')).toBeHidden();
    await expect(page.locator('#browser-stream-surface video')).toHaveCount(1);
    await page.screenshot({
      path: join(screenshotDirectory, `browser-stream-${width}-collapsed.png`),
      fullPage: true,
    });
    await streamToggle.click();
    await expect(streamToggle).toHaveAttribute('aria-expanded', 'true');
    await expect(page.locator('#browser-stream-surface')).toBeVisible();
    await autoFullscreen.uncheck();
    await expect
      .poll(() =>
        page.evaluate(
          () =>
            JSON.parse(localStorage.getItem('sunshine.webrtc.session_config') ?? '{}')
              .autoFullscreen,
        ),
      )
      .toBe(false);
    await page.screenshot({
      path: join(screenshotDirectory, `browser-stream-${width}-preferences.png`),
      fullPage: true,
    });
    await autoFullscreen.check();
    await page.locator('#browser-stream-fps').fill('20');
    await expect(page.locator('#browser-stream-max-frame-age')).toHaveValue('2');
    await page.locator('#browser-stream-fps').fill('60');
    await page.locator('#browser-stream-max-frame-age').fill('3');
    await page.screenshot({
      path: join(screenshotDirectory, `browser-stream-${width}-pacing.png`),
      fullPage: true,
    });

    await page.getByRole('button', { name: 'Start browser stream' }).click();
    await expect(page.getByText('Connected', { exact: true })).toBeVisible();
    await expect.poll(() => sessions.length).toBe(1);
    await streamToggle.scrollIntoViewIfNeeded();
    await streamToggle.click();
    await expect(streamToggle).toHaveAttribute('aria-expanded', 'false');
    await expect(
      page.getByText('Input forwarding pauses while the stream is minimized'),
    ).toBeVisible();
    await expect(page.getByRole('button', { name: 'Disconnect stream' })).toBeVisible();
    await streamToggle.focus();
    await page.screenshot({
      path: join(screenshotDirectory, `browser-stream-${width}-active-collapsed.png`),
      fullPage: false,
    });
    await streamToggle.click();
    await expect(streamToggle).toHaveAttribute('aria-expanded', 'true');
    await expect
      .poll(() =>
        page.evaluate(
          () =>
            (window as typeof window & { __browserStreamFullscreenCalls?: string[] })
              .__browserStreamFullscreenCalls?.length ?? 0,
        ),
      )
      .toBeGreaterThan(0);
    expect(sessions[0]).toMatchObject({
      video_pacing_mode: 'smoothness',
      video_pacing_slack_ms: 4,
      video_max_frame_age_ms: 50,
    });

    await page.getByRole('checkbox', { name: 'Show performance overlay' }).check();
    await expect(page.locator('.stream-performance-overlay')).toContainText('FPS:');
    await expect(page.locator('.stream-performance-overlay')).toContainText('Bitrate:');
    await expect(page.locator('.stream-performance-overlay')).toContainText('Latency:');
    await expect(page.locator('.stream-performance-overlay')).toContainText('Dropped:');
    await expect(page.locator('.stream-performance-overlay')).toContainText('Latency: 24 ms RTT');
    await expect(page.locator('.stream-performance-overlay')).toContainText('Dropped: 2');
    await expect(page.locator('.stream-performance-overlay')).toContainText(/FPS:\s+\d+/);
    await expect(page.locator('.stream-performance-overlay')).toContainText(/Bitrate:\s+\S+/);
    await expect(page.locator('.stream-performance-overlay')).toContainText('video/H264');
    await expect(page.locator('.stream-performance-overlay')).toHaveCSS('pointer-events', 'none');
    const pointerInputCount = await page.evaluate(
      () =>
        (
          (window as typeof window & { __browserStreamInputs?: unknown[] }).__browserStreamInputs ??
          []
        ).filter(
          (message) =>
            Boolean(message) &&
            typeof message === 'object' &&
            ['mouse_down', 'mouse_up'].includes((message as { type?: string }).type ?? ''),
        ).length,
    );
    await page.locator('.stream-surface').click({ position: { x: 40, y: 40 } });
    await expect
      .poll(() =>
        page.evaluate((before) => {
          const messages = (window as typeof window & { __browserStreamInputs?: unknown[] })
            .__browserStreamInputs;
          return (
            (messages?.filter(
              (message) =>
                Boolean(message) &&
                typeof message === 'object' &&
                ['mouse_down', 'mouse_up'].includes((message as { type?: string }).type ?? ''),
            ).length ?? 0) - before
          );
        }, pointerInputCount),
      )
      .toBe(2);
    await expect
      .poll(() =>
        page.evaluate(() => {
          const messages = (window as typeof window & { __browserStreamInputs?: unknown[] })
            .__browserStreamInputs;
          return messages
            ?.slice()
            .reverse()
            .find(
              (message) =>
                Boolean(message) &&
                typeof message === 'object' &&
                (message as { type?: string }).type === 'gamepad_state',
            );
        }),
      )
      .toMatchObject({
        type: 'gamepad_state',
        gamepadType: 1,
        buttons: 0x1000,
        lsX: 14959,
        lsY: 0,
      });
    await expect
      .poll(() =>
        page.evaluate(() => {
          const messages = (window as typeof window & { __browserStreamInputs?: unknown[] })
            .__browserStreamInputs;
          const connect = messages?.find(
            (message) =>
              Boolean(message) &&
              typeof message === 'object' &&
              (message as { type?: string }).type === 'gamepad_connect',
          ) as { capabilities?: number; supportedButtons?: number } | undefined;
          return connect;
        }),
      )
      .toMatchObject({ capabilities: 1 });
    await expect
      .poll(() =>
        page.evaluate(() => {
          const messages = (window as typeof window & { __browserStreamInputs?: unknown[] })
            .__browserStreamInputs;
          const connect = messages?.find(
            (message) =>
              Boolean(message) &&
              typeof message === 'object' &&
              (message as { type?: string }).type === 'gamepad_connect',
          ) as { supportedButtons?: number } | undefined;
          return connect?.supportedButtons;
        }),
      )
      .toBeGreaterThan(0x1000);

    await page.getByRole('checkbox', { name: 'Forward browser input' }).uncheck();
    await expect
      .poll(() =>
        page.evaluate(() => {
          const messages = (window as typeof window & { __browserStreamInputs?: unknown[] })
            .__browserStreamInputs;
          return messages?.some(
            (message) =>
              Boolean(message) &&
              typeof message === 'object' &&
              (message as { type?: string; buttons?: number }).type === 'gamepad_state' &&
              (message as { buttons?: number }).buttons === 0,
          );
        }),
      )
      .toBe(true);
    await expect
      .poll(() =>
        page.evaluate(() => {
          const messages = (window as typeof window & { __browserStreamInputs?: unknown[] })
            .__browserStreamInputs;
          return messages?.some(
            (message) =>
              Boolean(message) &&
              typeof message === 'object' &&
              (message as { type?: string; id?: number }).type === 'gamepad_disconnect' &&
              (message as { id?: number }).id === 0,
          );
        }),
      )
      .toBe(true);
    await page.getByRole('checkbox', { name: 'Forward browser input' }).check();
    await expect
      .poll(() =>
        page.evaluate(() => {
          const messages = (window as typeof window & { __browserStreamInputs?: unknown[] })
            .__browserStreamInputs;
          return messages?.filter(
            (message) =>
              Boolean(message) &&
              typeof message === 'object' &&
              (message as { type?: string; id?: number }).type === 'gamepad_connect' &&
              (message as { id?: number }).id === 0,
          ).length;
        }),
      )
      .toBeGreaterThan(1);

    await page.evaluate(() => {
      const gamepad = (
        window as typeof window & { __browserStreamGamepad?: { connected: boolean } }
      ).__browserStreamGamepad;
      if (gamepad) gamepad.connected = false;
    });
    await expect
      .poll(() =>
        page.evaluate(() => {
          const messages = (window as typeof window & { __browserStreamInputs?: unknown[] })
            .__browserStreamInputs;
          return messages?.filter(
            (message) =>
              Boolean(message) &&
              typeof message === 'object' &&
              (message as { type?: string; id?: number }).type === 'gamepad_disconnect' &&
              (message as { id?: number }).id === 0,
          ).length;
        }),
      )
      .toBeGreaterThan(1);
    await page.evaluate(() => {
      const gamepad = (
        window as typeof window & { __browserStreamGamepad?: { connected: boolean } }
      ).__browserStreamGamepad;
      if (gamepad) gamepad.connected = true;
    });
    await expect
      .poll(() =>
        page.evaluate(() => {
          const messages = (window as typeof window & { __browserStreamInputs?: unknown[] })
            .__browserStreamInputs;
          return messages?.filter(
            (message) =>
              Boolean(message) &&
              typeof message === 'object' &&
              (message as { type?: string; id?: number }).type === 'gamepad_connect' &&
              (message as { id?: number }).id === 0,
          ).length;
        }),
      )
      .toBeGreaterThan(2);

    await page.evaluate(() => {
      const channel = (
        window as typeof window & {
          __browserStreamInputChannel?: { onmessage?: (event: { data: string }) => void };
        }
      ).__browserStreamInputChannel;
      channel?.onmessage?.({
        data: JSON.stringify({
          type: 'gamepad_feedback',
          event: 'rumble',
          id: 0,
          lowfreq: 32767,
          highfreq: 16384,
        }),
      });
      window.dispatchEvent(new Event('blur'));
    });
    await expect
      .poll(() =>
        page.evaluate(() => {
          const messages = (window as typeof window & { __browserStreamInputs?: unknown[] })
            .__browserStreamInputs;
          return messages?.some(
            (message) =>
              Boolean(message) &&
              typeof message === 'object' &&
              (message as { type?: string; buttons?: number; lsX?: number }).type ===
                'gamepad_state' &&
              (message as { buttons?: number }).buttons === 0 &&
              (message as { lsX?: number }).lsX === 0,
          );
        }),
      )
      .toBe(true);
    await expect
      .poll(() =>
        page.evaluate(
          () =>
            (window as typeof window & { __browserStreamHaptics?: unknown[] })
              .__browserStreamHaptics?.length ?? 0,
        ),
      )
      .toBeGreaterThan(0);
    await page.screenshot({
      path: join(screenshotDirectory, `browser-stream-${width}-overlay.png`),
      fullPage: true,
    });
  });
}

test('browser stream auto fullscreen respects opt-out and retains collapsed state on reconnect', async ({
  page,
}) => {
  await installBrowserStreamFixtures(page);
  await page.setViewportSize({ width: 1440, height: 1000 });
  await page.goto('/v2/stream');

  const autoFullscreen = page.getByRole('checkbox', { name: 'Auto Fullscreen' });
  await autoFullscreen.uncheck();
  await page.getByRole('button', { name: 'Start browser stream' }).click();
  await expect(page.getByText('Connected', { exact: true })).toBeVisible();
  await expect
    .poll(() =>
      page.evaluate(
        () =>
          (window as typeof window & { __browserStreamFullscreenCalls?: string[] })
            .__browserStreamFullscreenCalls?.length ?? 0,
      ),
    )
    .toBe(0);

  const streamToggle = page.locator('[aria-controls="browser-stream-surface"]');
  await streamToggle.click();
  await expect(page.locator('#browser-stream-surface')).toBeHidden();
  await expect(page.locator('#browser-stream-surface video')).toHaveCount(1);
  await expect(page.getByRole('button', { name: 'Disconnect stream' })).toBeVisible();
  await expect(page.getByRole('checkbox', { name: 'Forward browser input' })).toBeChecked();

  await page.getByRole('button', { name: 'Disconnect stream' }).click();
  await expect(page.getByRole('button', { name: 'Start browser stream' })).toBeVisible();
  await expect(page.locator('#browser-stream-surface')).toBeHidden();

  await page.getByRole('button', { name: 'Start browser stream' }).click();
  await expect(page.getByText('Connected', { exact: true })).toBeVisible();
  await expect(page.locator('#browser-stream-surface')).toBeHidden();
  await expect(streamToggle).toHaveAttribute('aria-expanded', 'false');
});

test('browser stream falls back when the browser rejects native fullscreen', async ({ page }) => {
  await installBrowserStreamFixtures(page, { rejectFullscreen: true });
  await page.setViewportSize({ width: 1440, height: 1000 });
  await page.goto('/v2/stream');
  await page.getByRole('button', { name: 'Start browser stream' }).click();
  await expect(page.getByText('Connected', { exact: true })).toBeVisible();
  await expect(page.locator('.stream-surface--pseudo-fullscreen')).toBeVisible();

  await page.getByRole('button', { name: 'Exit fullscreen' }).click();
  await expect(page.locator('.stream-surface--pseudo-fullscreen')).toHaveCount(0);
  await page.getByRole('button', { name: 'Disconnect stream' }).click();
  await expect(page.locator('.stream-surface--pseudo-fullscreen')).toHaveCount(0);
});

test('browser stream requests fullscreen from the terminate confirmation gesture', async ({
  page,
}) => {
  await installBrowserStreamFixtures(page, {
    delayTerminateMs: 300,
    includeApp: true,
    runningSession: true,
  });
  await page.setViewportSize({ width: 1440, height: 1000 });
  await page.goto('/v2/stream');

  const streamToggle = page.locator('[aria-controls="browser-stream-surface"]');
  await streamToggle.click();
  await expect(page.getByRole('button', { name: 'Terminate' })).toBeVisible();
  await streamToggle.click();
  await page.getByRole('option', { name: 'Test Game' }).click();
  await page.getByRole('button', { name: 'Start browser stream' }).click();
  await expect(page.getByRole('dialog')).toBeVisible();
  await expect
    .poll(() =>
      page.evaluate(
        () =>
          (window as typeof window & { __browserStreamFullscreenCalls?: string[] })
            .__browserStreamFullscreenCalls?.length ?? 0,
      ),
    )
    .toBe(0);

  await page.getByRole('button', { name: 'Terminate & Start' }).click();
  // The close request is intentionally delayed. A fullscreen call observed
  // while it is pending proves it began in the trusted confirmation event.
  await expect
    .poll(() =>
      page.evaluate(
        () =>
          (window as typeof window & { __browserStreamFullscreenCalls?: string[] })
            .__browserStreamFullscreenCalls?.length ?? 0,
      ),
    )
    .toBeGreaterThan(0);
  await expect(page.getByText('Connected', { exact: true })).toBeVisible();
});

test('browser stream exits auto fullscreen when connection startup fails', async ({ page }) => {
  await installBrowserStreamFixtures(page, { failConnection: true, rejectFullscreen: true });
  await page.setViewportSize({ width: 1440, height: 1000 });
  await page.goto('/v2/stream');
  await page.getByRole('button', { name: 'Start browser stream' }).click();

  await expect(page.getByText(/WebRTC session identifier/)).toBeVisible();
  await expect(page.locator('.stream-surface--pseudo-fullscreen')).toHaveCount(0);
  await expect
    .poll(() =>
      page.evaluate(
        () =>
          (window as typeof window & { __browserStreamFullscreenCalls?: string[] })
            .__browserStreamFullscreenCalls?.length ?? 0,
      ),
    )
    .toBeGreaterThan(0);
});

async function touchStream(page: Page, type: string, options: Record<string, unknown> = {}) {
  await page.locator('.stream-surface').evaluate(
    (surface, { type, options }) => {
      const bounds = surface.querySelector('video')!.getBoundingClientRect();
      surface.dispatchEvent(
        new PointerEvent(type, {
          bubbles: true,
          cancelable: true,
          pointerType: 'touch',
          pointerId: 1,
          isPrimary: true,
          button: 0,
          buttons: type === 'pointerup' ? 0 : 1,
          clientX: bounds.left + bounds.width / 2,
          clientY: bounds.top + bounds.height / 2,
          width: 24,
          height: 24,
          ...options,
        }),
      );
    },
    { type, options },
  );
}

async function pointerMessages(page: Page) {
  return page.evaluate(() =>
    ((window as any).__browserStreamInputs as Record<string, unknown>[]).filter((input) =>
      ['mouse_move', 'mouse_down', 'mouse_up'].includes(String(input.type)),
    ),
  );
}

async function startTouchStream(page: Page, physical = true) {
  await installBrowserStreamFixtures(page);
  await page.goto('/v2/stream');
  if (!physical) {
    await page.evaluate(() => Object.defineProperty(navigator, 'getGamepads', { value: undefined }));
  }
  await page.getByRole('checkbox', { name: 'Auto Fullscreen' }).uncheck();
  await page.getByRole('button', { name: 'Start browser stream', exact: true }).click();
  await expect(page.getByText('Connected', { exact: true })).toBeVisible();
  await expect(page.locator('.stream-stage__input-status')).toHaveAttribute('data-ready', 'true');
}

test.describe('v2 touch browser gestures', () => {
  test.use({ hasTouch: true });

  for (const width of [390, 1440]) {
    test(`trusted tap sends exactly one left click at ${width}px`, async ({ page }) => {
      await page.setViewportSize({ width, height: 1000 });
      await startTouchStream(page);
      const surface = page.locator('.stream-surface');
      await expect(surface).toHaveCSS('touch-action', 'none');
      await surface.scrollIntoViewIfNeeded();
      const bounds = await surface.locator('video').boundingBox();
      await page.touchscreen.tap(bounds!.x + bounds!.width / 2, bounds!.y + bounds!.height / 2);
      expect(await pointerMessages(page)).toMatchObject([
        { type: 'mouse_down', button: 0, x: 0.5, y: 0.5 },
        { type: 'mouse_up', button: 0, x: 0.5, y: 0.5 },
      ]);
      expect(await pointerMessages(page)).toHaveLength(2);
    });
  }

  test('drag ignores every secondary event and clamps its release outside video', async ({
    page,
  }) => {
    await startTouchStream(page);
    await touchStream(page, 'pointerdown');
    const bounds = await page.locator('.stream-surface video').boundingBox();
    await touchStream(page, 'pointermove', { clientX: bounds!.x + bounds!.width * 0.8 });
    const before = await pointerMessages(page);
    expect(before.map((m) => m.type)).toEqual(['mouse_down', 'mouse_move']);
    for (const type of [
      'pointerdown',
      'pointermove',
      'pointerup',
      'pointercancel',
      'lostpointercapture',
    ]) {
      await touchStream(page, type, { pointerId: 2, isPrimary: false, clientX: bounds!.x });
    }
    expect(await pointerMessages(page)).toEqual(before);
    await touchStream(page, 'pointerup', {
      clientX: bounds!.x + bounds!.width + 100,
      clientY: bounds!.y + bounds!.height + 100,
    });
    expect((await pointerMessages(page)).at(-1)).toMatchObject({ type: 'mouse_up', x: 1, y: 1 });
    await touchStream(page, 'pointermove');
    await touchStream(page, 'pointerup');
    expect(await pointerMessages(page)).toHaveLength(3);
  });

  test('touches starting in letterboxing and nonprimary touches cannot become taps', async ({
    page,
  }) => {
    await startTouchStream(page);
    await page.locator('.stream-surface video').evaluate((video) => {
      Object.defineProperties(video, { videoWidth: { value: 100 }, videoHeight: { value: 100 } });
    });
    const bounds = await page.locator('.stream-surface video').boundingBox();
    await touchStream(page, 'pointerdown', { clientX: bounds!.x + 1 });
    await touchStream(page, 'pointermove');
    await touchStream(page, 'pointerup');
    await touchStream(page, 'pointerdown', { pointerId: 2, isPrimary: false });
    await touchStream(page, 'pointermove', { pointerId: 2, isPrimary: false });
    await touchStream(page, 'pointerup', { pointerId: 2, isPrimary: false });
    expect(await pointerMessages(page)).toEqual([]);
  });

  for (const end of ['pointercancel', 'lostpointercapture', 'blur', 'disable input', 'collapse']) {
    test(`${end} discards pending taps and releases drags exactly once`, async ({ page }) => {
      await startTouchStream(page);
      const stop = async () => {
        if (end === 'disable input')
          await page.getByRole('checkbox', { name: 'Forward browser input' }).uncheck();
        else if (end === 'collapse')
          await page.locator('[aria-controls="browser-stream-surface"]').click();
        else if (end === 'blur') await page.locator('.stream-surface').dispatchEvent('blur');
        else await touchStream(page, end);
      };
      const resume = async () => {
        if (end === 'disable input')
          await page.getByRole('checkbox', { name: 'Forward browser input' }).check();
        if (end === 'collapse')
          await page.locator('[aria-controls="browser-stream-surface"]').click();
      };
      await touchStream(page, 'pointerdown');
      await stop();
      await touchStream(page, 'pointerup');
      expect(await pointerMessages(page)).toEqual([]);
      await resume();
      await touchStream(page, 'pointerdown');
      const bounds = await page.locator('.stream-surface video').boundingBox();
      await touchStream(page, 'pointermove', { clientX: bounds!.x + bounds!.width * 0.8 });
      await stop();
      await touchStream(page, 'pointerup');
      expect((await pointerMessages(page)).map((m) => m.type)).toEqual([
        'mouse_down',
        'mouse_move',
        'mouse_up',
      ]);
    });
  }

  test('ordinary mouse still moves immediately and releases its button', async ({ page }) => {
    await startTouchStream(page);
    const surface = page.locator('.stream-surface');
    await surface.scrollIntoViewIfNeeded();
    const bounds = await surface.locator('video').boundingBox();
    await page.mouse.move(bounds!.x + bounds!.width * 0.4, bounds!.y + bounds!.height / 2);
    expect((await pointerMessages(page)).at(-1)).toMatchObject({ type: 'mouse_move' });
    expect((await pointerMessages(page)).at(-1)!.x).toBeCloseTo(0.4, 5);
    await page.mouse.down();
    expect((await pointerMessages(page)).at(-1)).toMatchObject({ type: 'mouse_down', button: 0 });
    const beforeOrphanTouch = await pointerMessages(page);
    // A primary touch that began outside the surface has no captured gesture.
    // Its later move/up/capture-loss must leave the real mouse button held.
    for (const type of ['pointermove', 'pointerup', 'pointercancel', 'lostpointercapture']) {
      await touchStream(page, type);
    }
    expect(await pointerMessages(page)).toEqual(beforeOrphanTouch);
    await page.mouse.move(bounds!.x + bounds!.width * 0.8, bounds!.y + bounds!.height / 2);
    await page.mouse.up();
    expect((await pointerMessages(page)).slice(-3).map((m) => m.type)).toEqual([
      'mouse_down',
      'mouse_move',
      'mouse_up',
    ]);
  });
});

test('v2 touch tap stays frozen and ignores secondary fingers', async ({ page }) => {
  await installBrowserStreamFixtures(page);
  await page.goto('/v2/stream');
  await page.getByRole('button', { name: 'Start browser stream', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Disconnect stream', exact: true })).toBeVisible();
  await touchStream(page, 'pointerdown');
  const bounds = await page.locator('.stream-surface video').boundingBox();
  await touchStream(page, 'pointermove', { clientX: bounds!.x + bounds!.width / 2 + 4 });
  for (const type of [
    'pointerdown',
    'pointermove',
    'pointerup',
    'pointercancel',
    'lostpointercapture',
  ]) {
    await touchStream(page, type, { pointerId: 2, isPrimary: false });
  }
  expect(await pointerMessages(page)).toEqual([]);
  await touchStream(page, 'pointerup', { clientX: bounds!.x + bounds!.width / 2 + 8 });
  expect(await pointerMessages(page)).toMatchObject([
    { type: 'mouse_down', x: 0.5, y: 0.5 },
    { type: 'mouse_up', x: 0.5, y: 0.5 },
  ]);
  await touchStream(page, 'pointerup');
  expect(await pointerMessages(page)).toHaveLength(2);
});

test('v2 touch drag survives secondary capture loss and releases on cancellation', async ({
  page,
}) => {
  await installBrowserStreamFixtures(page);
  await page.goto('/v2/stream');
  await page.getByRole('button', { name: 'Start browser stream', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Disconnect stream', exact: true })).toBeVisible();
  await expect(page.locator('.stream-surface')).toHaveCSS('touch-action', 'none');
  await touchStream(page, 'pointerdown');
  const bounds = await page.locator('.stream-surface video').boundingBox();
  await touchStream(page, 'pointermove', { clientX: bounds!.x + bounds!.width * 0.8 });
  const before = await pointerMessages(page);
  expect(before.map((m) => m.type)).toEqual(['mouse_down', 'mouse_move']);
  await touchStream(page, 'lostpointercapture', { pointerId: 2, isPrimary: false });
  expect(await pointerMessages(page)).toEqual(before);
  await touchStream(page, 'pointercancel');
  await touchStream(page, 'pointerup');
  expect((await pointerMessages(page)).map((m) => m.type)).toEqual([
    'mouse_down',
    'mouse_move',
    'mouse_up',
  ]);
});

test('touch controller stays hidden on desktop', async ({ page }) => {
  await startTouchStream(page);
  await expect(page.locator('#vp-pad')).toHaveCount(0);
});

test.describe('touch controller', () => {
  test.use({ hasTouch: true });

  test('keeps tablet controls and both exit paths available after surface fullscreen fails', async ({
    page,
  }) => {
    await page.setViewportSize({ width: 1180, height: 820 });
    await installBrowserStreamFixtures(page, { rejectFullscreen: true });
    await page.addInitScript(() => {
      Object.defineProperties(navigator, {
        vendor: { value: 'Apple Computer, Inc.' },
        platform: { value: 'MacIntel' },
        maxTouchPoints: { value: 5 },
      });
    });
    await page.goto('/v2/stream');
    // A video-only WebKit fallback would succeed but hide all the player controls.
    await page.evaluate(() => {
      Object.defineProperty(HTMLVideoElement.prototype, 'webkitEnterFullscreen', {
        value: () => {},
      });
    });
    const key = (name: string) => page.locator(`#vp-pad [data-k="${name}"]`);
    const fullscreen = page.locator('.stream-surface--pseudo-fullscreen');
    const swipe = page.locator('.stream-surface__exit-swipe');
    await expect(key('toggle')).toHaveCount(0);
    await page.getByRole('button', { name: 'Start browser stream', exact: true }).tap();
    await expect(fullscreen).toBeVisible();
    await expect(swipe).toBeVisible();
    await key('toggle').tap();
    await expect(swipe).toBeHidden();
    await key('mode').tap();
    await key('iPad').tap();
    expect(await page.evaluate(() => localStorage.getItem('vp.pad.profile'))).toBe('iPad');

    const session = await page.context().newCDPSession(page);
    const stick = (await key('LS').boundingBox())!;
    const a = (await key('0').boundingBox())!;
    const left = { id: 1, x: stick.x + stick.width * 0.8, y: stick.y + stick.height / 2 };
    const right = { id: 2, x: a.x + a.width / 2, y: a.y + a.height / 2 };
    const state = () =>
      page.evaluate(() =>
        (window as any).__browserStreamInputs.findLast(
          (input: Record<string, unknown>) => input.type === 'gamepad_state' && input.id === 1,
        ),
      );
    await session.send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [left] });
    await session.send('Input.dispatchTouchEvent', {
      type: 'touchStart',
      touchPoints: [left, right],
    });
    await expect.poll(state).toMatchObject({ buttons: 4096, activeMask: 3 });
    await expect.poll(async () => (await state()).lsX).toBeGreaterThan(30000);
    await session.send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
    await expect.poll(state).toMatchObject({ buttons: 0, lsX: 0 });
    expect(await pointerMessages(page)).toEqual([]);
    await page.touchscreen.tap(590, 410);
    expect((await pointerMessages(page)).map((input) => input.type)).toEqual([
      'mouse_down',
      'mouse_up',
    ]);
    await page.getByRole('button', { name: 'Exit fullscreen' }).tap();
    await expect(fullscreen).toHaveCount(0);

    await page.getByRole('button', { name: 'Fullscreen', exact: true }).tap();
    await key('lock').tap();
    await expect(swipe).toBeVisible();
    // Another finger can toggle the lock while the swipe finger is stationary.
    const pointer = { pointerType: 'touch', pointerId: 77, clientX: 40, clientY: 20 };
    await swipe.dispatchEvent('pointerdown', pointer);
    await key('lock').tap();
    await expect(swipe).toBeHidden();
    await key('lock').tap();
    await swipe.dispatchEvent('pointermove', { ...pointer, clientY: 180 });
    await expect(fullscreen).toBeVisible();

    const hint = (await swipe.boundingBox())!;
    const from = { x: hint.x + hint.width / 2, y: hint.y + hint.height / 2 };
    await session.send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [from] });
    await session.send('Input.dispatchTouchEvent', {
      type: 'touchMove',
      touchPoints: [{ ...from, y: from.y + 160 }],
    });
    await session.send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
    await expect(fullscreen).toHaveCount(0);
    await key('toggle').tap();
    await key('toggle').tap();
    await expect(key('lock')).toHaveAttribute('aria-pressed', 'true');
  });

  for (const physical of [true, false]) {
    test(
      physical ? 'shares the stream with a physical controller' : 'works without Gamepad API',
      async ({ page }) => {
        await page.setViewportSize(
          physical ? { width: 1180, height: 820 } : { width: 390, height: 844 },
        );
        await startTouchStream(page, physical);
        const pad = page.locator('#vp-pad');
        const key = (name: string) => pad.locator(`[data-k="${name}"]`);
        await expect(key('toggle')).toHaveAccessibleName('Show gamepad');
        await key('toggle').tap();
        await expect(key('lock')).toHaveAttribute('aria-pressed', 'true');
        await key('lock').tap();
        await expect(key('lock')).toHaveAttribute('aria-pressed', 'false');
        for (const profile of ['Mobile', 'iPad', 'Xbox']) {
          await key('mode').tap();
          await key(profile).tap();
          await expect(key('mode')).toBeFocused();
          await expect(key('mode')).toContainText(profile);
        }
        const state = () =>
          page.evaluate(
            (id) =>
              (window as any).__browserStreamInputs.findLast(
                (event: Record<string, unknown>) =>
                  event.type === 'gamepad_state' && event.id === id,
              ),
            physical ? 1 : 0,
          );

        await key('6').evaluate((button) => {
          // A synthetic pointer has no native capture. Lose it before the first poll.
          Object.defineProperty(button, 'setPointerCapture', {
            configurable: true,
            value: () => {},
          });
          for (const type of ['pointerdown', 'lostpointercapture']) {
            button.dispatchEvent(new PointerEvent(type, { bubbles: true, pointerId: 7, button: 0 }));
          }
          Reflect.deleteProperty(button, 'setPointerCapture');
        });
        await key('1').evaluate((button) => {
          // Reject the first B tap just as a full data channel would.
          const channel = (window as any).__browserStreamInputChannel;
          const send = channel.send.bind(channel);
          channel.send = (payload: string) => {
            const input = JSON.parse(payload);
            if (input.type === 'gamepad_state' && input.buttons === 8192) {
              channel.send = send;
              throw new DOMException('Send buffer full', 'OperationError');
            }
            send(payload);
          };
          for (const type of ['keydown', 'keyup'])
            button.dispatchEvent(new KeyboardEvent(type, { bubbles: true, key: 'Enter' }));
        });
        await expect
          .poll(() =>
            page.evaluate(
              (id) =>
                (window as any).__browserStreamInputs.some(
                  (input: Record<string, unknown>) =>
                    input.type === 'gamepad_state' && input.id === id && input.buttons === 8192,
                ),
              physical ? 1 : 0,
            ),
          )
          .toBe(true);
        await expect.poll(state).toMatchObject({ buttons: 0 });
        expect(
          await page.evaluate(() =>
            (window as any).__browserStreamInputs.some(
              (input: Record<string, unknown>) => input.type === 'gamepad_state' && input.lt === 255,
            ),
          ),
        ).toBe(false);
        await key('LS').scrollIntoViewIfNeeded();
        const stick = (await key('LS').boundingBox())!;
        await page.mouse.move(stick.x + stick.width * 0.8, stick.y + stick.height * 0.5);
        await page.mouse.down();
        await expect.poll(async () => (await state()).lsX).toBeGreaterThan(20000);
        await key('LS').dispatchEvent('pointercancel', { pointerId: 1 });
        await expect.poll(state).toMatchObject({ lsX: 0 });
        await page.mouse.up();
        await key('0').focus();
        await page.keyboard.down('Space');
        await expect.poll(state).toMatchObject({ buttons: 4096, activeMask: physical ? 3 : 1 });
        await page.keyboard.up('Space');
        await expect.poll(state).toMatchObject({ buttons: 0 });
        await key('toggle').tap();
        await expect(key('0')).toBeHidden();
        expect(await pointerMessages(page)).toEqual([]);
      },
    );
  }
});
