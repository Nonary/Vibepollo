import { join } from 'node:path';
import { tmpdir } from 'node:os';
import { localRoute, test, expect, type Page } from './fixtures';

const screenshotDirectory = process.env.VIBEPOLLO_TEST_OUTPUT || process.env.VIBESHINE_TEST_OUTPUT || join(tmpdir(), 'vibepollo-ui-results');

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

async function startTouchStream(page: Page) {
  await installBrowserStreamFixtures(page);
  await page.goto('/v2/stream');
  await page.getByRole('checkbox', { name: 'Auto Fullscreen' }).uncheck();
  await page.getByRole('button', { name: 'Start browser stream', exact: true }).click();
  await expect(page.getByText('Connected', { exact: true })).toBeVisible();
  await expect(page.locator('.stream-stage__input-status')).toHaveAttribute('data-ready', 'true');
}

test('gaming mouse lock forwards relative motion and releases held buttons on Escape', async ({ page }) => {
  await page.addInitScript(() => {
    let locked: Element | null = null;
    Object.defineProperty(document, 'pointerLockElement', { get: () => locked, configurable: true });
    Element.prototype.requestPointerLock = function () {
      locked = this;
      document.dispatchEvent(new Event('pointerlockchange'));
      return Promise.resolve();
    };
    document.exitPointerLock = () => {
      locked = null;
      document.dispatchEvent(new Event('pointerlockchange'));
    };
  });
  await startTouchStream(page);
  await page.keyboard.press('Control+Alt+Shift+KeyZ');
  await expect(page.getByRole('button', { name: 'Release Mouse (Escape / Ctrl+Alt+Shift+Z)' })).toBeVisible();
  await page.locator('.stream-surface').evaluate((surface) => {
    document.dispatchEvent(new MouseEvent('mousemove', {
      bubbles: true, movementX: 31, movementY: -17, clientX: -100, clientY: -100,
    }));
    surface.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true, button: 0 }));
  });
  const messages = await page.evaluate(() => (window as any).__browserStreamInputs);
  expect(messages).toContainEqual({ type: 'mouse_move_relative', dx: 31, dy: -17 });
  const down = messages.findLast((message: any) => message.type === 'mouse_down');
  expect(down).not.toHaveProperty('x');
  expect(down).not.toHaveProperty('y');
  await page.keyboard.press('Escape');
  await expect(page.getByRole('button', { name: 'Lock Mouse', exact: true })).toBeVisible();
  await page.keyboard.press('Control+Alt+Shift+KeyZ');
  await expect(page.getByRole('button', { name: 'Release Mouse (Escape / Ctrl+Alt+Shift+Z)' })).toBeVisible();
  await page.keyboard.press('Control+Alt+Shift+KeyZ');
  await expect(page.getByRole('button', { name: 'Lock Mouse', exact: true })).toBeVisible();
  expect((await pointerMessages(page)).at(-1)).toMatchObject({ type: 'mouse_up', button: 0 });
});

test('stream side buttons cancel local navigation and forward to the host', async ({ page }) => {
  await startTouchStream(page);
  for (const button of [3, 4]) {
    const canceled = await page.locator('.stream-surface').evaluate((surface, button) => {
      const bounds = surface.querySelector('video')!.getBoundingClientRect();
      const options = {
        bubbles: true, cancelable: true, button,
        clientX: bounds.left + bounds.width / 2,
        clientY: bounds.top + bounds.height / 2,
      };
      surface.dispatchEvent(new PointerEvent('pointerdown', { ...options, pointerType: 'mouse' }));
      const down = !surface.dispatchEvent(new MouseEvent('mousedown', options));
      surface.dispatchEvent(new PointerEvent('pointerup', { ...options, pointerType: 'mouse' }));
      const up = !surface.dispatchEvent(new MouseEvent('mouseup', options));
      const click = !surface.dispatchEvent(new MouseEvent('auxclick', options));
      return { down, up, click };
    }, button);
    expect(canceled).toEqual({ down: true, up: true, click: true });
    const messages = await pointerMessages(page);
    expect(messages).toContainEqual(expect.objectContaining({ type: 'mouse_down', button }));
    expect(messages).toContainEqual(expect.objectContaining({ type: 'mouse_up', button }));
  }
});

test('stream right click suppresses the client menu and forwards to the host', async ({ page }) => {
  await startTouchStream(page);
  const surface = page.locator('.stream-surface');
  await surface.click({ button: 'right' });
  const messages = await pointerMessages(page);
  expect(messages).toContainEqual(expect.objectContaining({ type: 'mouse_down', button: 2 }));
  expect(messages).toContainEqual(expect.objectContaining({ type: 'mouse_up', button: 2 }));
  expect(await surface.evaluate((element) => !element.dispatchEvent(
    new MouseEvent('contextmenu', { bubbles: true, cancelable: true, button: 2 }),
  ))).toBe(true);
  await page.getByRole('checkbox', { name: 'Forward browser input' }).uncheck();
  expect(await surface.evaluate((element) => element.dispatchEvent(
    new MouseEvent('contextmenu', { bubbles: true, cancelable: true, button: 2 }),
  ))).toBe(true);
});

test('gaming mouse lock reports permission denial', async ({ page }) => {
  await page.addInitScript(() => {
    Element.prototype.requestPointerLock = () => Promise.reject(new Error('Denied'));
  });
  await startTouchStream(page);
  await page.getByRole('button', { name: 'Lock Mouse', exact: true }).click();
  await expect(page.getByRole('alert')).toContainText('Mouse lock was denied');
});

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
