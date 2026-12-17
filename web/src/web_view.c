/**
 * Raven Web - web_view.c
 * The web view: a custom widget of Raven that shows the pictures of a page
 * of the browser and sends it what the user does.
 *
 * A view is a "target" of the browser (a tab). It is created, then attached
 * to (which gives the session all later commands name), and from then on it
 * is ready. Commands asked before that wait in a list.
 *
 * Ready means set up: the page is attached to, and the browser answered
 * every command that prepares it (its events, the bridge of the page, the
 * pictures). Only then does what waits go out, the first page to show
 * included: a navigation sent with them may be done before the page listens
 * (Chromium answers it from another process), and the view would then miss
 * its address, its title and every picture of a page that does not move.
 */

#include "web_internal.h"
#include <raven/raven_backend.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

typedef enum rw_state_t {
	/** Asked the browser for a page. */
	RW_STATE_CREATING = 0,
	/** Asked to be attached to it. */
	RW_STATE_ATTACHING,
	/** Attached: the commands that prepare the page are on their way (rw_view_t::setup_left). */
	RW_STATE_SETTING_UP,
	RW_STATE_READY,
	RW_STATE_FAILED
} rw_state_t;

typedef enum rw_kind_t {
	RW_KIND_NONE = 0,
	RW_KIND_CREATE,
	RW_KIND_ATTACH,
	/** A script of the application: its callback wants the result. */
	RW_KIND_SCRIPT,
	RW_KIND_HISTORY,
	/** The selection of the page, for the clipboard. */
	RW_KIND_COPY,
	/** The title of the page, asked when it has loaded. */
	RW_KIND_TITLE,
	/** A command that prepares the page: the view is ready once all of them are answered. */
	RW_KIND_SETUP,
	/** A picture of the page asked for when the screencast sent none (rw_view_want_picture). */
	RW_KIND_CAPTURE,
	/** The pictures were started, or the size told: refused while a page replaces another, and asked again. */
	RW_KIND_CAST,
	RW_KIND_SIZE
} rw_kind_t;

/* How long the view waits for a picture of the screencast before it asks the browser for one, and how many times. */
#define RW_PICTURE_WAIT 0.3
#define RW_PICTURE_TRIES 10
/* How long after its size changed a page is taken to have arranged itself. */
#define RW_SETTLE 0.15
/* Starting and loading are only told when they take longer than this: for less, it would be a flicker. */
#define RW_LONG 0.6

/** A command whose answer is awaited. */
typedef struct rw_request_t {
	struct rw_request_t* next;
	int id;
	rw_kind_t kind;
	RWebResultCallback callback;
	void* user;
} rw_request_t;

/** A command asked before the view was ready. */
typedef struct rw_pending_t {
	struct rw_pending_t* next;
	char* method;
	char* params;
	rw_kind_t kind;
	RWebResultCallback callback;
	void* user;
} rw_pending_t;

typedef struct rw_view_t {
	struct rw_view_t* next;
	Rid widget;
	rw_state_t state;
	/** RW_STATE_SETTING_UP: the answers still awaited. */
	int setup_left;
	char* target;
	char* session;
	Rid texture;
	char* url;
	char* title;
	int loading;
	/** Something was asked to be shown: until then the view holds the empty page it was created with. */
	int has_page;
	/**
	 * The script that writes a page given as text, held until the empty page
	 * asked before it has finished loading (html_started: it began to).
	 */
	char* html_write;
	int html_started;
	/** Entries of the history to go back and forward to, or -1. */
	int back_entry, forward_entry;
	/** What the browser was last told about the size of the page. */
	float sent_width, sent_height, sent_scale, sent_zoom;
	float zoom;
	RWebFrames frames;
	int quality;
	rw_request_t* requests;
	rw_pending_t* pending;
	rw_pending_t* pending_last;
	RWebMessageCallback message_callback;
	void* message_user;
	RWebEventCallback event_callback;
	void* event_user;
	/** Mouse buttons held, as the protocol counts them. */
	int buttons;
	/*
	 * The screencast only sends a picture when the page is drawn again: one
	 * drawn before it started, or before its size was set, sends none. When
	 * the picture was asked (picture_wanted) and none came since
	 * (picture_time), the view asks for one (capturing, picture_asked).
	 */
	double picture_wanted;
	double picture_time;
	double picture_asked;
	int capturing;
	/** Pictures asked since one last came: the view stops asking after RW_PICTURE_TRIES. */
	int picture_tries;
	/** R_TRUE while a timer will look whether a picture came. */
	int picture_timer;
	/** When a picture of another size than the page was last shown, or 0 (rw_view_show_picture). */
	double picture_soft;
	/** When the size was last told, and how many pictures are still asked for since (rw_view_settle). */
	double sized_at;
	int settle, settle_timer;
	int picture_width, picture_height;
	/** The picture that is shown, as it came (Rweb_view_copy_picture). */
	uint8_t* pixels;
	float picture_scale;
	float picture_edge[3];
	/* corners of the page as it is drawn (Rweb_view_set_corner_radius) */
	float corner_radius;
	/** The page that was asked has been reached: before, the pictures are of the empty one, and are not shown. */
	int page_reached;
	/** When a picture came that nobody has looked at yet, or 0. The pictures stop (cast_paused) until the view is looked at. */
	double unseen_since;
	int cast_paused;
	/** Commands refused in a row (RW_KIND_CAST, RW_KIND_SIZE): after RW_PICTURE_TRIES, no more. */
	int refused;
	double created_at, loading_since;
	RWebInputCallback input_callback;
	void* input_user;
	char error[256];
} rw_view_t;

static rw_view_t* g_rw_views = NULL;

/** What every page gets before its own scripts run: window.raven.postMessage. */
static const char g_rw_bridge[] =
	"(function(){ if (window.raven) return;"
	" window.raven = { postMessage: function(message) {"
	" window.ravenPostMessage(typeof message === 'string' ? message : JSON.stringify(message)); } }; })();";

/*
 * The pointer over the page is drawn by Raven: the page says which one it
 * wants, each time that changes.
 */
static const char g_rw_cursor[] =
	"(function(){ var last = '', tell = window.ravenCursor; if (!tell) return;"
	" addEventListener('mousemove', function(event) {"
	" var target = event.target, cursor = 'default';"
	" try { cursor = target && target.nodeType === 1 ? getComputedStyle(target).cursor : 'default';"
	" cursor = cursor.split(',').pop().trim();"
	" if (cursor === 'auto') cursor = target.isContentEditable || target.tagName === 'TEXTAREA' ||"
	" (target.tagName === 'INPUT' && !/^(button|submit|reset|checkbox|radio|range|color|file|image)$/.test(target.type)) ? 'text' : 'default';"
	" } catch (error) { cursor = 'default'; }"
	" if (cursor !== last) { last = cursor; tell(cursor); } }, { capture: true, passive: true }); })();";

/* ---------------------------------------------------------------------------
 *  Lists
 * ------------------------------------------------------------------------- */

static rw_view_t* rw_view_of(Rid widget) {
	rw_view_t* view;
	for (view = g_rw_views; view; view = view->next) {
		if (view->widget == widget) return view;
	}
	return NULL;
}

/* The view of a public function, which reports the mistake itself. */
static rw_view_t* rw_view_checked(Rid widget, const char* function) {
	rw_view_t* view = rw_view_of(widget);
	if (!view || !Rwidget_is_valid(widget)) {
		fprintf(stderr, "[raven_web] %s: not a web view\n", function);
		return NULL;
	}
	return view;
}

static int rw_view_alive(const rw_view_t* wanted) {
	const rw_view_t* view;
	for (view = g_rw_views; view; view = view->next) {
		if (view == wanted) return 1;
	}
	return 0;
}

static void rw_view_set(char** field, const char* value) {
	rw_free(*field);
	*field = rw_strdup(value ? value : "");
}

static void rw_view_notify(rw_view_t* view, RWebEvent event) {
	Rid widget = view->widget;
	if (view->event_callback) view->event_callback(widget, event, view->event_user);
	if (Rwidget_is_valid(widget)) Rwidget_invalidate(widget);
}

static void rw_view_fail(rw_view_t* view, const char* reason) {
	rw_request_t* request;
	rw_pending_t* pending;
	if (view->state == RW_STATE_FAILED) return;
	view->state = RW_STATE_FAILED;
	view->loading = 0;
	snprintf(view->error, sizeof(view->error), "%s", reason ? reason : "");
	/* the scripts that were waiting learn that no answer will come */
	request = view->requests;
	view->requests = NULL;
	pending = view->pending;
	view->pending = view->pending_last = NULL;
	while (request) {
		rw_request_t* next = request->next;
		if (request->kind == RW_KIND_SCRIPT && request->callback && rw_view_alive(view)) request->callback(view->widget, NULL, view->error, request->user);
		rw_free(request);
		request = next;
	}
	while (pending) {
		rw_pending_t* next = pending->next;
		if (pending->kind == RW_KIND_SCRIPT && pending->callback && rw_view_alive(view)) pending->callback(view->widget, NULL, view->error, pending->user);
		rw_free(pending->method);
		rw_free(pending->params);
		rw_free(pending);
		pending = next;
	}
	if (rw_view_alive(view)) rw_view_notify(view, R_WEB_EVENT_FAILED);
}

/* ---------------------------------------------------------------------------
 *  Commands
 * ------------------------------------------------------------------------- */

static void rw_view_expect(rw_view_t* view, int id, rw_kind_t kind, RWebResultCallback callback, void* user) {
	rw_request_t* request;
	if (kind == RW_KIND_NONE) return;
	if (id == 0) {
		if (kind == RW_KIND_SCRIPT && callback) callback(view->widget, NULL, "the browser stopped", user);
		return;
	}
	request = (rw_request_t*)rw_alloc(sizeof(rw_request_t));
	if (!request) return;
	request->id = id;
	request->kind = kind;
	request->callback = callback;
	request->user = user;
	request->next = view->requests;
	view->requests = request;
}

/* Sends a command to the page of a view, now or when the view is ready. */
static void rw_view_send(rw_view_t* view, const char* method, const char* params, rw_kind_t kind, RWebResultCallback callback, void* user) {
	if (view->state == RW_STATE_FAILED) {
		if (kind == RW_KIND_SCRIPT && callback) callback(view->widget, NULL, view->error, user);
		return;
	}
	if (view->state != RW_STATE_READY) {
		rw_pending_t* pending = (rw_pending_t*)rw_alloc(sizeof(rw_pending_t));
		if (!pending) return;
		memset(pending, 0, sizeof(*pending));
		pending->method = rw_strdup(method);
		pending->params = rw_strdup(params);
		pending->kind = kind;
		pending->callback = callback;
		pending->user = user;
		if (view->pending_last) view->pending_last->next = pending;
		else view->pending = pending;
		view->pending_last = pending;
		return;
	}
	rw_view_expect(view, rw_browser_send(view->session, method, params), kind, callback, user);
}

static void rw_view_script(rw_view_t* view, const char* script, rw_kind_t kind, RWebResultCallback callback, void* user) {
	rw_text_t params;
	memset(&params, 0, sizeof(params));
	rw_text_puts(&params, "{\"expression\":");
	rw_text_json(&params, script);
	rw_text_puts(&params, ",\"returnByValue\":true,\"awaitPromise\":true,\"userGesture\":true}");
	rw_view_send(view, "Runtime.evaluate", params.data, kind, callback, user);
	rw_text_free(&params);
}

/* Forgets a page given as text that was not written yet (another page was asked meanwhile). */
static void rw_view_drop_html(rw_view_t* view) {
	rw_free(view->html_write);
	view->html_write = NULL;
	view->html_started = 0;
}

static void rw_view_want_picture(rw_view_t* view);

/* The size of the pictures of the page, in pixels of the screen. */
static void rw_view_pixels(const rw_view_t* view, int* width, int* height) {
	*width = (int)floorf(view->sent_width * view->sent_scale + 0.5f);
	*height = (int)floorf(view->sent_height * view->sent_scale + 0.5f);
	if (*width < 1) *width = 1;
	if (*height < 1) *height = 1;
}

static void rw_view_settle_later(rw_view_t* view, double delay);

/*
 * Tells the browser how large the page is shown. The screencast gives
 * pictures of the size of the view of the browser, whatever the density of
 * the page: the view gets the pixels of the screen (setVisibleSize) and the
 * page is drawn scaled up to them (scale), so a page that moves is as sharp
 * as one that rests. The view goes last: the size of the page sets it too.
 * (A picture that comes between the two has another size, and is not shown.)
 */
static void rw_view_metrics(rw_view_t* view, float width, float height, float scale) {
	char params[200];
	float zoom = view->zoom > 0.0f ? view->zoom : 1.0f, density = scale * zoom;
	int pixels_wide, pixels_high, w, h;
	view->sent_width = width;
	view->sent_height = height;
	view->sent_scale = scale;
	view->sent_zoom = zoom;
	rw_view_pixels(view, &pixels_wide, &pixels_high);
	w = (int)floorf((float)pixels_wide / density + 0.5f);
	h = (int)floorf((float)pixels_high / density + 0.5f);
	if (w < 1) w = 1;
	if (h < 1) h = 1;
	/* (a page counts whole pixels of its own: the density is what makes them cover the view to its edges) */
	density = fmaxf((float)pixels_wide / (float)w, (float)pixels_high / (float)h);
	snprintf(params, sizeof(params), "{\"width\":%d,\"height\":%d,\"deviceScaleFactor\":%.5f,\"scale\":%.5f,\"mobile\":false}", w, h, (double)density, (double)density);
	rw_view_send(view, "Emulation.setDeviceMetricsOverride", params, RW_KIND_SIZE, NULL, NULL);
	snprintf(params, sizeof(params), "{\"width\":%d,\"height\":%d}", pixels_wide, pixels_high);
	rw_view_send(view, "Emulation.setVisibleSize", params, RW_KIND_SIZE, NULL, NULL);
	if (view->state == RW_STATE_READY) rw_view_want_picture(view);
	view->sized_at = Rget_time();
	view->settle = 2;
	rw_view_settle_later(view, RW_SETTLE);
}

static void rw_view_cast(rw_view_t* view) {
	char params[120];
	if (view->frames == R_WEB_FRAMES_JPEG) snprintf(params, sizeof(params), "{\"format\":\"jpeg\",\"quality\":%d,\"everyNthFrame\":1}", view->quality);
	else snprintf(params, sizeof(params), "{\"format\":\"png\",\"everyNthFrame\":1}");
	rw_view_send(view, "Page.startScreencast", params, RW_KIND_CAST, NULL, NULL);
}

static void rw_view_ready(rw_view_t* view);

/* A command that prepares the page, sent at once (what is asked meanwhile waits): its answer is counted. */
static void rw_view_setup(rw_view_t* view, const char* method, const char* params) {
	int id = rw_browser_send(view->session, method, params);
	if (!id) return;
	view->setup_left++;
	rw_view_expect(view, id, RW_KIND_SETUP, NULL, NULL);
}

/* The session exists: the page is prepared, and the view is ready once the browser answered (rw_view_ready). */
static void rw_view_attached(rw_view_t* view) {
	rw_text_t params;
	char cast[120];
	view->state = RW_STATE_SETTING_UP;
	view->setup_left = 0;
	rw_view_setup(view, "Page.enable", NULL);
	rw_view_setup(view, "Runtime.enable", NULL);
	rw_view_setup(view, "Runtime.addBinding", "{\"name\":\"ravenPostMessage\"}");
	rw_view_setup(view, "Runtime.addBinding", "{\"name\":\"ravenCursor\"}");
	memset(&params, 0, sizeof(params));
	rw_text_puts(&params, "{\"source\":");
	rw_text_json(&params, g_rw_bridge);
	rw_text_puts(&params, "}");
	rw_view_setup(view, "Page.addScriptToEvaluateOnNewDocument", params.data);
	rw_text_free(&params);
	memset(&params, 0, sizeof(params));
	rw_text_puts(&params, "{\"source\":");
	rw_text_json(&params, g_rw_cursor);
	rw_text_puts(&params, "}");
	rw_view_setup(view, "Page.addScriptToEvaluateOnNewDocument", params.data);
	rw_text_free(&params);
	/* the page believes it has the focus: carets blink, :focus applies */
	rw_view_setup(view, "Emulation.setFocusEmulationEnabled", "{\"enabled\":true}");
	/* the pictures, from now on: the first page is drawn while it loads */
	if (view->frames == R_WEB_FRAMES_JPEG) snprintf(cast, sizeof(cast), "{\"format\":\"jpeg\",\"quality\":%d,\"everyNthFrame\":1}", view->quality);
	else snprintf(cast, sizeof(cast), "{\"format\":\"png\",\"everyNthFrame\":1}");
	rw_view_setup(view, "Page.startScreencast", cast);
	/* (nothing could be sent: the browser is gone, and says so by itself) */
	if (view->setup_left == 0) rw_view_ready(view);
}

/* Prepared: what was asked meanwhile is sent, in the order it was asked. */
static void rw_view_ready(rw_view_t* view) {
	rw_pending_t* pending = view->pending;
	view->pending = view->pending_last = NULL;
	view->state = RW_STATE_READY;
	if (view->sent_width > 0.0f) rw_view_metrics(view, view->sent_width, view->sent_height, view->sent_scale);

	while (pending) {
		rw_pending_t* next = pending->next;
		if (rw_view_alive(view) && view->state == RW_STATE_READY) {
			rw_view_expect(view, rw_browser_send(view->session, pending->method, pending->params), pending->kind, pending->callback, pending->user);
		}
		rw_free(pending->method);
		rw_free(pending->params);
		rw_free(pending);
		pending = next;
	}
	if (rw_view_alive(view) && Rwidget_is_valid(view->widget)) Rwidget_invalidate(view->widget);
}

static void rw_view_open(rw_view_t* view) {
	if (!rw_browser_start()) {
		rw_view_fail(view, rw_browser_error());
		return;
	}
	view->state = RW_STATE_CREATING;
	rw_view_expect(view, rw_browser_send(NULL, "Target.createTarget", "{\"url\":\"about:blank\"}"), RW_KIND_CREATE, NULL, NULL);
}

/* ---------------------------------------------------------------------------
 *  What the browser says
 * ------------------------------------------------------------------------- */

static rw_view_t* rw_view_by_session(const char* session) {
	rw_view_t* view;
	if (!session) return NULL;
	for (view = g_rw_views; view; view = view->next) {
		if (view->session && strcmp(view->session, session) == 0) return view;
	}
	return NULL;
}

static rw_view_t* rw_view_by_target(const char* target) {
	rw_view_t* view;
	if (!target) return NULL;
	for (view = g_rw_views; view; view = view->next) {
		if (view->target && strcmp(view->target, target) == 0) return view;
	}
	return NULL;
}

static rw_view_t* rw_view_by_widget(Rid widget) {
	rw_view_t* view;
	for (view = g_rw_views; view; view = view->next) {
		if (view->widget == widget) return view;
	}
	return NULL;
}

static void rw_view_picture_later(rw_view_t* view);

/* Somebody looks at the page (again): its pictures come. */
static void rw_view_seen(rw_view_t* view) {
	view->unseen_since = 0.0;
	if (!view->cast_paused || view->state != RW_STATE_READY) return;
	view->cast_paused = 0;
	rw_view_cast(view);
	rw_view_want_picture(view);
}

/* The pixels of the page become its texture. The view keeps them while it shows them (and sets *taken to NULL). */
static void rw_view_show_picture(rw_view_t* view, uint8_t** taken, int width, int height) {
	const uint8_t* pixels = *taken;
	int expected_width, expected_height, fits;
	int has_picture = view->texture != R_INVALID_ID && Rtexture_is_valid(view->texture);
	double now = Rget_time();
	const uint8_t* corner = pixels + ((size_t)width * (size_t)height - 1) * 4;
	rw_view_pixels(view, &expected_width, &expected_height);
	fits = view->sent_width <= 0.0f || (abs(width - expected_width) <= 1 && abs(height - expected_height) <= 1);
	if (getenv("RAVEN_WEB_TRACE")) fprintf(stderr, "[raven_web] %.3f picture %dx%d, asked %dx%d\n", now, width, height, expected_width, expected_height);
	/* (the empty page the view was created with would be a white flash) */
	if (!view->page_reached) return;
	/* one made for the size before, that arrives late: the right one is on its way */
	if (!fits && has_picture && now - view->picture_wanted < 2.0 * RW_PICTURE_WAIT) return;

	if (has_picture) Rtexture_update(view->texture, pixels, width, height);
	else view->texture = Rtexture_create_from_pixels(pixels, width, height);
	view->picture_width = width;
	view->picture_height = height;
	view->picture_scale = view->sent_scale;
	if (view->pixels) Rpixels_free(view->pixels);
	view->pixels = *taken;
	*taken = NULL;
	view->picture_edge[0] = (float)corner[0] / 255.0f;
	view->picture_edge[1] = (float)corner[1] / 255.0f;
	view->picture_edge[2] = (float)corner[2] / 255.0f;
	Rwidget_invalidate(view->widget);
	/* a page that moves where nobody looks (another page of the application, a hidden window) is left alone */
	if (view->unseen_since <= 0.0) {
		view->unseen_since = now;
	} else if (!view->cast_paused && now - view->unseen_since > 0.5) {
		view->cast_paused = 1;
		rw_view_send(view, "Page.stopScreencast", NULL, RW_KIND_NONE, NULL, NULL);
	}
	/*
	 * A browser that keeps sending another size: its pictures are shown as
	 * they come, and only when the page rests is one of the right size asked.
	 * Asked while it moves, the two would take turns on the screen.
	 */
	if (!fits) {
		view->picture_soft = now;
		view->picture_wanted = now;
		view->picture_tries = 0;
		rw_view_picture_later(view);
		return;
	}
	view->picture_soft = 0.0;
	view->picture_time = now;
	view->picture_tries = 0;
}

static void rw_view_picture_timer(Rid timer, void* user_data);

static void rw_view_picture_later(rw_view_t* view) {
	if (view->picture_timer) return;
	view->picture_timer = 1;
	Rtimer_create(RW_PICTURE_WAIT, R_FALSE, rw_view_picture_timer, (void*)(uintptr_t)view->widget);
}

static void rw_view_picture_timer(Rid timer, void* user_data) {
	rw_view_t* view = rw_view_by_widget((Rid)(uintptr_t)user_data);
	(void)timer;
	if (!view) return;
	view->picture_timer = 0;
	/* (a picture came since it was wanted: nothing to do) */
	if (view->state == RW_STATE_FAILED || view->picture_time >= view->picture_wanted) return;
	if (view->picture_tries >= RW_PICTURE_TRIES || view->cast_paused) return;
	if (view->picture_soft > 0.0 && Rget_time() - view->picture_soft < 0.9 * RW_PICTURE_WAIT) {
		/* (the page still moves) */
		rw_view_picture_later(view);
		return;
	}
	/* not ready yet, or a picture already asked: looked at again later */
	if (view->state == RW_STATE_READY && !view->capturing) {
		view->capturing = 1;
		view->picture_tries++;
		view->picture_asked = Rget_time();
		rw_view_send(view, "Page.captureScreenshot", "{\"format\":\"png\"}", RW_KIND_CAPTURE, NULL, NULL);
	}
	rw_view_picture_later(view);
}

/*
 * A page whose size changed sends a picture of the new size before it has
 * arranged itself to it, and sometimes none after: the browser is asked for
 * one once the size rests, and for another for what the page does later.
 */
static void rw_view_settle(Rid timer, void* user_data) {
	rw_view_t* view = rw_view_by_widget((Rid)(uintptr_t)user_data);
	(void)timer;
	if (!view) return;
	view->settle_timer = 0;
	if (view->state == RW_STATE_FAILED || view->settle <= 0) return;
	if (view->state != RW_STATE_READY || view->capturing || Rget_time() - view->sized_at < 0.9 * RW_SETTLE) {
		rw_view_settle_later(view, RW_SETTLE);
		return;
	}
	view->settle--;
	/* (nobody looks: a picture is wanted when somebody does) */
	if (!view->cast_paused) {
		view->capturing = 1;
		view->picture_asked = Rget_time();
		rw_view_send(view, "Page.captureScreenshot", "{\"format\":\"png\"}", RW_KIND_CAPTURE, NULL, NULL);
	}
	if (view->settle > 0) rw_view_settle_later(view, 3.0 * RW_SETTLE);
}

static void rw_view_settle_later(rw_view_t* view, double delay) {
	if (view->settle_timer) return;
	view->settle_timer = 1;
	Rtimer_create(delay, R_FALSE, rw_view_settle, (void*)(uintptr_t)view->widget);
}

/* Something that changes the picture was asked (the size, a new page): a picture should come. */
static void rw_view_want_picture(rw_view_t* view) {
	view->picture_wanted = Rget_time();
	view->picture_tries = 0;
	rw_view_picture_later(view);
}

static void rw_view_repaint(Rid timer, void* user_data) {
	Rid widget = (Rid)(uintptr_t)user_data;
	(void)timer;
	if (rw_view_by_widget(widget) && Rwidget_is_valid(widget)) Rwidget_invalidate(widget);
}

/* What takes long is said, what does not is not: drawn again when it has taken long. */
static void rw_view_repaint_later(rw_view_t* view) {
	Rtimer_create(RW_LONG + 0.05, R_FALSE, rw_view_repaint, (void*)(uintptr_t)view->widget);
}

static void rw_view_navigated(rw_view_t* view, const char* url) {
	Rid widget = view->widget;
	if (url && strcmp(url, "about:blank") != 0) view->page_reached = 1;
	if (!url || (view->url && strcmp(view->url, url) == 0)) return;
	rw_view_set(&view->url, url);
	rw_view_send(view, "Page.getNavigationHistory", NULL, RW_KIND_HISTORY, NULL, NULL);
	rw_view_notify(view, R_WEB_EVENT_NAVIGATED);
	/* the action of the widget: what OnChanged names in XML */
	if (rw_view_alive(view) && Rwidget_is_valid(widget)) {
		const char* action = Rwidget_get_action(widget);
		if (action && action[0]) Raction_fire(action, widget);
	}
}

static void rw_answer(rw_view_t* view, rw_request_t* request, const rw_json_t* message) {
	const rw_json_t* error = rw_json_get(message, "error");
	const rw_json_t* result = rw_json_get(message, "result");
	switch (request->kind) {
		case RW_KIND_CREATE: {
			const char* target = rw_json_string(result, "targetId", NULL);
			char params[200];
			if (!target) {
				rw_view_fail(view, rw_json_string(error, "message", "The browser could not open a page."));
				return;
			}
			rw_view_set(&view->target, target);
			view->state = RW_STATE_ATTACHING;
			snprintf(params, sizeof(params), "{\"targetId\":\"%.120s\",\"flatten\":true}", target);
			rw_view_expect(view, rw_browser_send(NULL, "Target.attachToTarget", params), RW_KIND_ATTACH, NULL, NULL);
			break;
		}
		case RW_KIND_ATTACH: {
			const char* session = rw_json_string(result, "sessionId", NULL);
			if (!session) {
				rw_view_fail(view, rw_json_string(error, "message", "The browser could not open a page."));
				return;
			}
			rw_view_set(&view->session, session);
			rw_view_attached(view);
			break;
		}
		case RW_KIND_CAPTURE: {
			const rw_json_t* data = rw_json_get(result, "data");
			view->capturing = 0;
			/* (a picture of the screencast came meanwhile: it is newer) */
			if (!data || data->type != RW_JSON_STRING || view->picture_time >= view->picture_asked) break;
			{
				size_t bytes = 0;
				uint8_t* file = rw_base64_decode(data->string, data->length, &bytes);
				int width = 0, height = 0;
				uint8_t* pixels = file ? Rimage_decode(file, bytes, &width, &height) : NULL;
				rw_free(file);
				if (pixels) {
					rw_view_show_picture(view, &pixels, width, height);
					if (pixels) Rpixels_free(pixels);
				}
			}
			break;
		}
		case RW_KIND_CAST:
		case RW_KIND_SIZE:
			if (!error) {
				view->refused = 0;
			} else if (++view->refused <= RW_PICTURE_TRIES) {
				/* (the next paint asks again: rw_view_seen, rw_view_paint) */
				if (request->kind == RW_KIND_CAST) view->cast_paused = 1;
				else view->sent_zoom = 0.0f;
				Rtimer_create(0.1, R_FALSE, rw_view_repaint, (void*)(uintptr_t)view->widget);
			}
			break;
		case RW_KIND_SETUP:
			/* (a command the browser refused only leaves the page without that: it is shown all the same) */
			if (view->state == RW_STATE_SETTING_UP && --view->setup_left <= 0) rw_view_ready(view);
			break;
		case RW_KIND_SCRIPT: {
			const rw_json_t* exception = rw_json_get(result, "exceptionDetails");
			rw_text_t text;
			if (!request->callback) return;
			memset(&text, 0, sizeof(text));
			if (error || exception) {
				const char* reason = error ? rw_json_string(error, "message", "the script could not be run")
					: rw_json_string(exception, "exception.description", rw_json_string(exception, "text", "the script failed"));
				request->callback(view->widget, NULL, reason, request->user);
				return;
			}
			/* (a script that gives nothing, or something that cannot be written as JSON, gives null) */
			rw_json_write(&text, rw_json_get(result, "result.value"));
			request->callback(view->widget, text.data ? text.data : "null", NULL, request->user);
			rw_text_free(&text);
			break;
		}
		case RW_KIND_HISTORY: {
			const rw_json_t* entries = rw_json_get(result, "entries");
			const rw_json_t* entry;
			int current = (int)rw_json_number(result, "currentIndex", -1.0), index = 0;
			int back = -1, forward = -1;
			for (entry = entries ? entries->first : NULL; entry; entry = entry->next, index++) {
				/* (the empty page every view starts on is not somewhere to go back to) */
				if (index == current - 1 && !(index == 0 && strcmp(rw_json_string(entry, "url", ""), "about:blank") == 0)) back = (int)rw_json_number(entry, "id", -1.0);
				if (index == current + 1) forward = (int)rw_json_number(entry, "id", -1.0);
			}
			if (back != view->back_entry || forward != view->forward_entry) {
				view->back_entry = back;
				view->forward_entry = forward;
				/* (the buttons of the application follow) */
				rw_view_notify(view, R_WEB_EVENT_NAVIGATED);
			}
			break;
		}
		case RW_KIND_COPY: {
			const char* text = rw_json_string(result, "result.value", NULL);
			if (text && text[0]) Rclipboard_set_text(text);
			break;
		}
		case RW_KIND_TITLE: {
			const char* title = rw_json_string(result, "result.value", NULL);
			if (title && (!view->title || strcmp(view->title, title) != 0)) {
				rw_view_set(&view->title, title);
				rw_view_notify(view, R_WEB_EVENT_TITLE);
			}
			break;
		}
		default:
			break;
	}
}

/* The pointer a page asks for, by its name in CSS. */
static RCursor rw_cursor(const char* name) {
	static const struct { const char* name; RCursor cursor; } cursors[] = {
		{ "pointer", R_CURSOR_HAND }, { "text", R_CURSOR_IBEAM }, { "vertical-text", R_CURSOR_IBEAM }, { "crosshair", R_CURSOR_CROSSHAIR },
		{ "move", R_CURSOR_MOVE }, { "grab", R_CURSOR_HAND }, { "grabbing", R_CURSOR_MOVE }, { "all-scroll", R_CURSOR_MOVE },
		{ "ew-resize", R_CURSOR_RESIZE_H }, { "e-resize", R_CURSOR_RESIZE_H }, { "w-resize", R_CURSOR_RESIZE_H }, { "col-resize", R_CURSOR_RESIZE_H },
		{ "ns-resize", R_CURSOR_RESIZE_V }, { "n-resize", R_CURSOR_RESIZE_V }, { "s-resize", R_CURSOR_RESIZE_V }, { "row-resize", R_CURSOR_RESIZE_V },
		{ "nwse-resize", R_CURSOR_RESIZE_NWSE }, { "nw-resize", R_CURSOR_RESIZE_NWSE }, { "se-resize", R_CURSOR_RESIZE_NWSE },
		{ "nesw-resize", R_CURSOR_RESIZE_NESW }, { "ne-resize", R_CURSOR_RESIZE_NESW }, { "sw-resize", R_CURSOR_RESIZE_NESW },
		{ "not-allowed", R_CURSOR_NOT_ALLOWED }, { "no-drop", R_CURSOR_NOT_ALLOWED }, { "none", R_CURSOR_NONE }
	};
	size_t i;
	for (i = 0; i < sizeof(cursors) / sizeof(cursors[0]); i++) {
		if (strcmp(cursors[i].name, name) == 0) return cursors[i].cursor;
	}
	return R_CURSOR_ARROW;
}

static void rw_event(rw_view_t* view, const char* method, const rw_json_t* params) {
	if (strcmp(method, "Page.frameStartedLoading") == 0) {
		if (view->html_write && view->target && strcmp(rw_json_string(params, "frameId", ""), view->target) == 0) view->html_started = 1;
		if (view->target && strcmp(rw_json_string(params, "frameId", ""), view->target) == 0 && !view->loading) {
			view->loading = 1;
			view->loading_since = Rget_time();
			rw_view_repaint_later(view);
			rw_view_notify(view, R_WEB_EVENT_LOADING);
		}
	} else if (strcmp(method, "Page.frameStoppedLoading") == 0) {
		if (view->html_write && view->html_started && view->target && strcmp(rw_json_string(params, "frameId", ""), view->target) == 0) {
			/* the empty page is there: the page given as text can be written into it */
			char* script = view->html_write;
			view->html_write = NULL;
			view->html_started = 0;
			rw_view_script(view, script, RW_KIND_NONE, NULL, NULL);
			rw_free(script);
		}
		if (view->target && strcmp(rw_json_string(params, "frameId", ""), view->target) == 0 && view->loading) {
			view->loading = 0;
			rw_view_send(view, "Page.getNavigationHistory", NULL, RW_KIND_HISTORY, NULL, NULL);
			rw_view_notify(view, R_WEB_EVENT_LOADED);
		}
	} else if (strcmp(method, "Page.frameNavigated") == 0) {
		/* the page itself, not a frame inside it */
		if (!rw_json_get(params, "frame.parentId")) rw_view_navigated(view, rw_json_string(params, "frame.url", NULL));
	} else if (strcmp(method, "Page.navigatedWithinDocument") == 0) {
		if (view->target && strcmp(rw_json_string(params, "frameId", ""), view->target) == 0) rw_view_navigated(view, rw_json_string(params, "url", NULL));
	} else if (strcmp(method, "Page.domContentEventFired") == 0 || strcmp(method, "Page.loadEventFired") == 0) {
		rw_view_want_picture(view);
		/* (the browser only tells the titles of the pages it loaded itself, not of those written into the view) */
		rw_view_script(view, "document.title || location.href", RW_KIND_TITLE, NULL, NULL);
		/* (asked again here: when the page has only just been reached, the history may not hold it yet) */
		rw_view_send(view, "Page.getNavigationHistory", NULL, RW_KIND_HISTORY, NULL, NULL);
	} else if (strcmp(method, "Page.javascriptDialogOpening") == 0) {
		/* alert, confirm, prompt: nobody can see them; they are accepted so that the page goes on */
		rw_view_send(view, "Page.handleJavaScriptDialog", "{\"accept\":true}", RW_KIND_NONE, NULL, NULL);
	} else if (strcmp(method, "Page.windowOpen") == 0) {
		/* a link that asks for a new window opens here */
		const char* url = rw_json_string(params, "url", NULL);
		if (url && url[0]) Rweb_view_load_url(view->widget, url);
	} else if (strcmp(method, "Runtime.bindingCalled") == 0) {
		if (strcmp(rw_json_string(params, "name", ""), "ravenCursor") == 0) {
			Rwidget_set_cursor(view->widget, rw_cursor(rw_json_string(params, "payload", "")));
		} else if (strcmp(rw_json_string(params, "name", ""), "ravenPostMessage") == 0 && view->message_callback) {
			view->message_callback(view->widget, rw_json_string(params, "payload", ""), view->message_user);
		}
	} else if (strcmp(method, "Inspector.targetCrashed") == 0) {
		rw_view_fail(view, "The page stopped working.");
	}
}

void rw_views_incoming(rw_incoming_t* incoming) {
	rw_json_document_t document;
	rw_view_t* view;

	if (incoming->closed) {
		/* nothing will come any more */
		/* (when it left by itself, how it ended: what to look for) */
		const char* reason = incoming->closed == 2 ? "The browser was stopped." : rw_browser_stop_reason();
		for (view = g_rw_views; view; view = view->next) {
			if (view->state != RW_STATE_FAILED) {
				rw_view_fail(view, reason);
				/* (a callback may have deleted views: start again) */
				view = g_rw_views;
				if (!view) break;
			}
		}
		if (incoming->closed == 1) rw_browser_stop();
		return;
	}
	if (incoming->pixels) {
		view = rw_view_by_session(incoming->session);
		if (!view || !Rwidget_is_valid(view->widget)) return;
		rw_view_show_picture(view, &incoming->pixels, incoming->width, incoming->height);
		return;
	}
	if (!incoming->message) return;
	/* RAVEN_WEB_TRACE=1 shows what the browser says */
	if (getenv("RAVEN_WEB_TRACE")) fprintf(stderr, "[raven_web] %.3f < %.300s\n", Rget_time(), incoming->message);
	if (!rw_json_parse(&document, incoming->message, incoming->size)) return;
	{
		const rw_json_t* id = rw_json_get(document.root, "id");
		const char* method = rw_json_string(document.root, "method", NULL);
		if (id && id->type == RW_JSON_NUMBER) {
			/* the answer to a command: the view that waits for it */
			int number = (int)id->number;
			for (view = g_rw_views; view; view = view->next) {
				rw_request_t** link;
				for (link = &view->requests; *link; link = &(*link)->next) {
					if ((*link)->id == number) {
						rw_request_t* request = *link;
						*link = request->next;
						rw_answer(view, request, document.root);
						rw_free(request);
						rw_json_free(&document);
						return;
					}
				}
			}
		} else if (method) {
			const rw_json_t* params = rw_json_get(document.root, "params");
			const char* session = rw_json_string(document.root, "sessionId", NULL);
			if (session) {
				view = rw_view_by_session(session);
				if (view) rw_event(view, method, params);
			} else if (strcmp(method, "Target.targetInfoChanged") == 0) {
				view = rw_view_by_target(rw_json_string(params, "targetInfo.targetId", NULL));
				if (view) {
					const char* title = rw_json_string(params, "targetInfo.title", "");
					if (title[0] && (!view->title || strcmp(view->title, title) != 0)) {
						rw_view_set(&view->title, title);
						rw_view_notify(view, R_WEB_EVENT_TITLE);
					}
				}
			} else if (strcmp(method, "Target.targetCreated") == 0) {
				/* a window opened by one of our pages: there is nowhere to show it */
				const char* opener = rw_json_string(params, "targetInfo.openerId", NULL);
				const char* target = rw_json_string(params, "targetInfo.targetId", NULL);
				if (opener && target && rw_view_by_target(opener)) {
					char close[200];
					snprintf(close, sizeof(close), "{\"targetId\":\"%.120s\"}", target);
					rw_browser_send(NULL, "Target.closeTarget", close);
				}
			} else if (strcmp(method, "Target.targetCrashed") == 0 || strcmp(method, "Target.targetDestroyed") == 0) {
				view = rw_view_by_target(rw_json_string(params, "targetId", NULL));
				if (view) rw_view_fail(view, "The page stopped working.");
			}
		}
	}
	rw_json_free(&document);
}

/* ---------------------------------------------------------------------------
 *  The widget
 * ------------------------------------------------------------------------- */

static void rw_view_measure(Rid widget, float* width, float* height, void* user_data) {
	(void)widget;
	(void)user_data;
	*width = 480.0f;
	*height = 320.0f;
}

static void rw_view_paint(Rid widget, RPainter* painter, float width, float height, void* user_data) {
	rw_view_t* view = (rw_view_t*)user_data;
	float scale = Rwindow_get_scale(Rwidget_get_window(widget));
	float r, g, b, a;
	double now = Rget_time();
	if (scale <= 0.0f) scale = 1.0f;

	rw_view_seen(view);
	/* the page follows the size of the widget */
	if (width >= 1.0f && height >= 1.0f && view->state != RW_STATE_FAILED &&
		(fabsf(width - view->sent_width) > 0.5f || fabsf(height - view->sent_height) > 0.5f || scale != view->sent_scale || view->zoom != view->sent_zoom)) {
		if (view->state == RW_STATE_READY) {
			rw_view_metrics(view, width, height, scale);
		} else {
			/* (sent when the view is ready) */
			view->sent_width = width;
			view->sent_height = height;
			view->sent_scale = scale;
			view->sent_zoom = view->zoom;
		}
	}

	Rdraw_push_clip_rect(painter, 0.0f, 0.0f, width, height);
	if (view->texture != R_INVALID_ID && Rtexture_is_valid(view->texture)) {
		/*
		 * While the view changes size, the picture of the size before keeps its
		 * own and the rest takes its colour: stretched, the page would wobble.
		 */
		float shown_width = width, shown_height = height;
		int pixels_wide, pixels_high;
		rw_view_pixels(view, &pixels_wide, &pixels_high);
		if (view->picture_soft <= 0.0 && view->picture_scale > 0.0f &&
			(abs(view->picture_width - pixels_wide) > 1 || abs(view->picture_height - pixels_high) > 1)) {
			shown_width = (float)view->picture_width / view->picture_scale;
			shown_height = (float)view->picture_height / view->picture_scale;
			Rdraw_rect(painter, 0.0f, 0.0f, width, height, view->corner_radius, view->picture_edge[0], view->picture_edge[1], view->picture_edge[2], 1.0f);
		}
		Rdraw_image_rounded(painter, view->texture, 0.0f, 0.0f, shown_width, shown_height, view->corner_radius, 1.0f, 1.0f, 1.0f, 1.0f);
	} else {
		Rwidget_get_color(widget, R_COLOR_INPUT, &r, &g, &b, &a);
		Rdraw_rect(painter, 0.0f, 0.0f, width, height, view->corner_radius, r, g, b, a);
	}
	if (view->state == RW_STATE_FAILED || (view->texture == R_INVALID_ID && now - view->created_at > RW_LONG)) {
		/* what is going on, where the page would be */
		const char* text = view->state == RW_STATE_FAILED ? view->error : "Starting the browser...";
		float text_width = 0.0f, text_height = 0.0f;
		Rfont_measure_text(R_INVALID_ID, 0.0f, text, &text_width, &text_height);
		Rwidget_get_color(widget, R_COLOR_TEXT, &r, &g, &b, &a);
		if (view->state == RW_STATE_FAILED && view->texture != R_INVALID_ID) {
			/* over the last picture of the page: on a band, to be readable */
			float pr, pg, pb, pa;
			Rwidget_get_color(widget, R_COLOR_POPUP, &pr, &pg, &pb, &pa);
			Rdraw_rect(painter, 0.0f, height * 0.5f - text_height, width, text_height * 2.0f, 0.0f, pr, pg, pb, 0.92f);
		}
		Rdraw_text(painter, R_INVALID_ID, 0.0f, floorf((width - text_width) * 0.5f), floorf((height - text_height) * 0.5f), text, r, g, b, a * 0.75f);
	}
	if (view->loading && now - view->loading_since > RW_LONG) {
		/* a page is on its way */
		Rwidget_get_color(widget, R_COLOR_ACCENT, &r, &g, &b, &a);
		Rdraw_rect(painter, view->corner_radius, 0.0f, width - view->corner_radius * 2.0f, 2.0f, 0.0f, r, g, b, a);
	}
	Rdraw_pop_clip_rect(painter);
}

/* A modifier mask of Raven as the protocol wants it: Alt 1, Ctrl 2, Meta 4, Shift 8. */
static int rw_modifiers(Ruint modifiers) {
	return ((modifiers & R_MOD_ALT) ? 1 : 0) | ((modifiers & R_MOD_CTRL) ? 2 : 0) | ((modifiers & R_MOD_SUPER) ? 4 : 0) | ((modifiers & R_MOD_SHIFT) ? 8 : 0);
}

static void rw_view_mouse(rw_view_t* view, const char* type, const REvent* event, const char* button, int clicks, float delta_x, float delta_y) {
	char params[320];
	/* (the browser takes the place in its view, which has the pixels of the screen: rw_view_metrics) */
	float scale = view->sent_scale > 0.0f ? view->sent_scale : 1.0f;
	snprintf(params, sizeof(params),
		"{\"type\":\"%s\",\"x\":%.2f,\"y\":%.2f,\"modifiers\":%d,\"button\":\"%s\",\"buttons\":%d,\"clickCount\":%d,\"deltaX\":%.2f,\"deltaY\":%.2f}",
		type, (double)(event->local_x * scale), (double)(event->local_y * scale), rw_modifiers(event->modifiers), button, view->buttons, clicks,
		(double)delta_x, (double)delta_y);
	rw_view_send(view, "Input.dispatchMouseEvent", params, RW_KIND_NONE, NULL, NULL);
}

typedef struct rw_key_t {
	RKey key;
	int code;
	const char* physical;
	const char* name;
} rw_key_t;

/* The keys that are not characters: their Windows code, their place on the keyboard, their name for the page. */
static const rw_key_t g_rw_keys[] = {
	{ R_KEY_ESCAPE, 27, "Escape", "Escape" }, { R_KEY_ENTER, 13, "Enter", "Enter" }, { R_KEY_KP_ENTER, 13, "NumpadEnter", "Enter" },
	{ R_KEY_TAB, 9, "Tab", "Tab" }, { R_KEY_BACKSPACE, 8, "Backspace", "Backspace" }, { R_KEY_INSERT, 45, "Insert", "Insert" },
	{ R_KEY_DELETE, 46, "Delete", "Delete" }, { R_KEY_RIGHT, 39, "ArrowRight", "ArrowRight" }, { R_KEY_LEFT, 37, "ArrowLeft", "ArrowLeft" },
	{ R_KEY_DOWN, 40, "ArrowDown", "ArrowDown" }, { R_KEY_UP, 38, "ArrowUp", "ArrowUp" }, { R_KEY_PAGE_UP, 33, "PageUp", "PageUp" },
	{ R_KEY_PAGE_DOWN, 34, "PageDown", "PageDown" }, { R_KEY_HOME, 36, "Home", "Home" }, { R_KEY_END, 35, "End", "End" },
	{ R_KEY_SPACE, 32, "Space", " " }, { R_KEY_LEFT_SHIFT, 16, "ShiftLeft", "Shift" }, { R_KEY_RIGHT_SHIFT, 16, "ShiftRight", "Shift" },
	{ R_KEY_LEFT_CTRL, 17, "ControlLeft", "Control" }, { R_KEY_RIGHT_CTRL, 17, "ControlRight", "Control" },
	{ R_KEY_LEFT_ALT, 18, "AltLeft", "Alt" }, { R_KEY_RIGHT_ALT, 18, "AltRight", "Alt" },
	{ R_KEY_LEFT_SUPER, 91, "MetaLeft", "Meta" }, { R_KEY_RIGHT_SUPER, 92, "MetaRight", "Meta" },
	{ R_KEY_F1, 112, "F1", "F1" }, { R_KEY_F2, 113, "F2", "F2" }, { R_KEY_F3, 114, "F3", "F3" }, { R_KEY_F4, 115, "F4", "F4" },
	{ R_KEY_F5, 116, "F5", "F5" }, { R_KEY_F6, 117, "F6", "F6" }, { R_KEY_F7, 118, "F7", "F7" }, { R_KEY_F8, 119, "F8", "F8" },
	{ R_KEY_F9, 120, "F9", "F9" }, { R_KEY_F10, 121, "F10", "F10" }, { R_KEY_F11, 122, "F11", "F11" }, { R_KEY_F12, 123, "F12", "F12" }
};

static void rw_view_key(rw_view_t* view, const REvent* event, int down) {
	rw_text_t params;
	char physical[16], name[8];
	const char* key_physical = "";
	const char* key_name = "";
	const char* command = NULL;
	int code = 0;
	size_t i;

	for (i = 0; i < sizeof(g_rw_keys) / sizeof(g_rw_keys[0]); i++) {
		if (g_rw_keys[i].key == event->key) {
			code = g_rw_keys[i].code;
			key_physical = g_rw_keys[i].physical;
			key_name = g_rw_keys[i].name;
			break;
		}
	}
	if (!code && event->key >= R_KEY_A && event->key <= R_KEY_Z) {
		code = (int)event->key;
		snprintf(physical, sizeof(physical), "Key%c", (char)event->key);
		snprintf(name, sizeof(name), "%c", (char)((event->modifiers & R_MOD_SHIFT) ? event->key : event->key + 32));
		key_physical = physical;
		key_name = name;
	} else if (!code && event->key >= R_KEY_0 && event->key <= R_KEY_9) {
		code = (int)event->key;
		snprintf(physical, sizeof(physical), "Digit%c", (char)event->key);
		snprintf(name, sizeof(name), "%c", (char)event->key);
		key_physical = physical;
		key_name = name;
	}
	if (!code) return;

	if (down && (event->modifiers & R_MOD_CTRL) && !(event->modifiers & R_MOD_ALT)) {
		/* the shortcuts of editing are commands of the browser; its clipboard is not the one of the system, so text is carried over by hand */
		switch (event->key) {
			case R_KEY_A: command = "selectAll"; break;
			case R_KEY_Z: command = (event->modifiers & R_MOD_SHIFT) ? "redo" : "undo"; break;
			case R_KEY_Y: command = "redo"; break;
			case R_KEY_C:
				rw_view_script(view, "String(window.getSelection())", RW_KIND_COPY, NULL, NULL);
				break;
			case R_KEY_X:
				rw_view_script(view, "String(window.getSelection())", RW_KIND_COPY, NULL, NULL);
				command = "delete";
				break;
			case R_KEY_V: {
				const char* text = Rclipboard_get_text();
				if (text && text[0]) {
					memset(&params, 0, sizeof(params));
					rw_text_puts(&params, "{\"text\":");
					rw_text_json(&params, text);
					rw_text_puts(&params, "}");
					rw_view_send(view, "Input.insertText", params.data, RW_KIND_NONE, NULL, NULL);
					rw_text_free(&params);
				}
				return;
			}
			default:
				break;
		}
	}

#if defined(__APPLE__)
	/* Chrome on macOS takes the editing keys from their commands only (as its own NSResponder would) */
	if (down && !command && !(event->modifiers & (R_MOD_CTRL | R_MOD_ALT))) {
		int shift = (event->modifiers & R_MOD_SHIFT) != 0;
		switch (code) {
			case 8: command = "deleteBackward"; break;
			case 46: command = "deleteForward"; break;
			case 37: command = shift ? "moveLeftAndModifySelection" : "moveLeft"; break;
			case 39: command = shift ? "moveRightAndModifySelection" : "moveRight"; break;
			case 38: command = shift ? "moveUpAndModifySelection" : "moveUp"; break;
			case 40: command = shift ? "moveDownAndModifySelection" : "moveDown"; break;
			case 36: command = shift ? "moveToBeginningOfLineAndModifySelection" : "moveToBeginningOfLine"; break;
			case 35: command = shift ? "moveToEndOfLineAndModifySelection" : "moveToEndOfLine"; break;
			default: break;
		}
	}
#endif

	memset(&params, 0, sizeof(params));
	/* Enter carries its character: that is what validates a form or breaks a line */
	if (down && code == 13) rw_text_puts(&params, "{\"type\":\"keyDown\",\"text\":\"\\r\"");
	else rw_text_printf(&params, "{\"type\":\"%s\"", down ? "rawKeyDown" : "keyUp");
	rw_text_printf(&params, ",\"modifiers\":%d,\"windowsVirtualKeyCode\":%d,\"code\":", rw_modifiers(event->modifiers), code);
	rw_text_json(&params, key_physical);
	rw_text_puts(&params, ",\"key\":");
	rw_text_json(&params, key_name);
	if (down && event->repeat) rw_text_puts(&params, ",\"autoRepeat\":true");
	if (command) rw_text_printf(&params, ",\"commands\":[\"%s\"]", command);
	rw_text_puts(&params, "}");
	rw_view_send(view, "Input.dispatchKeyEvent", params.data, RW_KIND_NONE, NULL, NULL);
	rw_text_free(&params);
}

static void rw_view_text(rw_view_t* view, const REvent* event) {
	rw_text_t params;
	char utf8[8];
	Ruint c = event->codepoint;
	int length = 0;
	if (c < 0x20 || c == 0x7F || (event->modifiers & R_MOD_CTRL)) return;
	if (c < 0x80) {
		utf8[length++] = (char)c;
	} else if (c < 0x800) {
		utf8[length++] = (char)(0xC0 | (c >> 6));
		utf8[length++] = (char)(0x80 | (c & 0x3F));
	} else if (c < 0x10000) {
		utf8[length++] = (char)(0xE0 | (c >> 12));
		utf8[length++] = (char)(0x80 | ((c >> 6) & 0x3F));
		utf8[length++] = (char)(0x80 | (c & 0x3F));
	} else {
		utf8[length++] = (char)(0xF0 | (c >> 18));
		utf8[length++] = (char)(0x80 | ((c >> 12) & 0x3F));
		utf8[length++] = (char)(0x80 | ((c >> 6) & 0x3F));
		utf8[length++] = (char)(0x80 | (c & 0x3F));
	}
	utf8[length] = 0;
	memset(&params, 0, sizeof(params));
#if defined(__APPLE__)
	/* Chrome on macOS drops the "char" key events: the text is inserted as such */
	rw_text_puts(&params, "{\"text\":");
	rw_text_json(&params, utf8);
	rw_text_puts(&params, "}");
	rw_view_send(view, "Input.insertText", params.data, RW_KIND_NONE, NULL, NULL);
#else
	rw_text_puts(&params, "{\"type\":\"char\",\"text\":");
	rw_text_json(&params, utf8);
	rw_text_printf(&params, ",\"modifiers\":%d}", rw_modifiers(event->modifiers));
	rw_view_send(view, "Input.dispatchKeyEvent", params.data, RW_KIND_NONE, NULL, NULL);
#endif
	rw_text_free(&params);
}

static const char* rw_button_name(RMouseButton button, int* mask) {
	switch (button) {
		case R_MOUSE_LEFT: *mask = 1; return "left";
		case R_MOUSE_RIGHT: *mask = 2; return "right";
		case R_MOUSE_MIDDLE: *mask = 4; return "middle";
		case R_MOUSE_X1: *mask = 8; return "back";
		case R_MOUSE_X2: *mask = 16; return "forward";
		default: *mask = 0; return "none";
	}
}

static int rw_view_event(Rid widget, const REvent* event, void* user_data) {
	rw_view_t* view = (rw_view_t*)user_data;
	const char* button;
	int mask = 0;
	if (view->state == RW_STATE_FAILED) return R_FALSE;
	/* the application first: what it takes, the page does not get */
	if (view->input_callback && view->input_callback(widget, event, view->input_user)) return R_TRUE;
	switch (event->type) {
		case R_EVENT_MOUSE_MOVE:
			rw_view_mouse(view, "mouseMoved", event, (view->buttons & 1) ? "left" : "none", 0, 0.0f, 0.0f);
			return R_TRUE;
		case R_EVENT_MOUSE_LEAVE:
			/* the page stops showing what was under the pointer */
			if (!view->buttons) rw_view_send(view, "Input.dispatchMouseEvent", "{\"type\":\"mouseMoved\",\"x\":-1,\"y\":-1}", RW_KIND_NONE, NULL, NULL);
			return R_FALSE;
		case R_EVENT_MOUSE_DOWN:
			button = rw_button_name(event->button, &mask);
			view->buttons |= mask;
			Rwidget_focus(widget);
			rw_view_mouse(view, "mousePressed", event, button, event->clicks > 0 ? event->clicks : 1, 0.0f, 0.0f);
			return R_TRUE;
		case R_EVENT_MOUSE_UP:
			button = rw_button_name(event->button, &mask);
			view->buttons &= ~mask;
			rw_view_mouse(view, "mouseReleased", event, button, 1, 0.0f, 0.0f);
			return R_TRUE;
		case R_EVENT_MOUSE_WHEEL:
			/* (the wheel of Raven counts lines, up is positive; the page counts pixels, down is positive) */
			rw_view_mouse(view, "mouseWheel", event, "none", 0, -event->wheel_x * 100.0f, -event->wheel_y * 100.0f);
			return R_TRUE;
		case R_EVENT_KEY_DOWN:
			rw_view_key(view, event, 1);
			return R_TRUE;
		case R_EVENT_KEY_UP:
			rw_view_key(view, event, 0);
			return R_TRUE;
		case R_EVENT_TEXT:
			rw_view_text(view, event);
			return R_TRUE;
		default:
			return R_FALSE;
	}
}

static void rw_view_destroyed(Rid widget, void* user_data) {
	rw_view_t* view = (rw_view_t*)user_data;
	rw_view_t** link;
	rw_request_t* request;
	rw_pending_t* pending;
	(void)widget;
	for (link = &g_rw_views; *link; link = &(*link)->next) {
		if (*link == view) {
			*link = view->next;
			break;
		}
	}
	if (view->target && rw_browser_running()) {
		char params[200];
		snprintf(params, sizeof(params), "{\"targetId\":\"%.120s\"}", view->target);
		rw_browser_send(NULL, "Target.closeTarget", params);
	}
	if (view->texture != R_INVALID_ID && Ris_initialized() && Rtexture_is_valid(view->texture)) Rtexture_destroy(view->texture);
	for (request = view->requests; request;) {
		rw_request_t* next = request->next;
		rw_free(request);
		request = next;
	}
	for (pending = view->pending; pending;) {
		rw_pending_t* next = pending->next;
		rw_free(pending->method);
		rw_free(pending->params);
		rw_free(pending);
		pending = next;
	}
	if (view->pixels) Rpixels_free(view->pixels);
	rw_free(view->target);
	rw_free(view->session);
	rw_free(view->url);
	rw_free(view->title);
	rw_free(view->html_write);
	rw_free(view);
	/* the browser only runs while there is something to show */
	if (!g_rw_views) rw_browser_stop();
}

/* ---------------------------------------------------------------------------
 *  Public API
 * ------------------------------------------------------------------------- */

Rid Rweb_view_create(void) {
	rw_view_t* view;
	Rid widget = Rwidget_create(R_WIDGET_CUSTOM);
	if (widget == R_INVALID_ID) return R_INVALID_ID;
	view = (rw_view_t*)rw_alloc(sizeof(rw_view_t));
	if (!view) {
		Rwidget_destroy(widget);
		return R_INVALID_ID;
	}
	memset(view, 0, sizeof(*view));
	view->widget = widget;
	view->texture = R_INVALID_ID;
	view->zoom = 1.0f;
	view->frames = R_WEB_FRAMES_PNG;
	view->quality = 85;
	view->back_entry = view->forward_entry = -1;
	view->created_at = Rget_time();
	view->url = rw_strdup("");
	view->title = rw_strdup("");
	view->next = g_rw_views;
	g_rw_views = view;
	Rcustom_set_paint_callback(widget, rw_view_paint, view);
	Rcustom_set_measure_callback(widget, rw_view_measure, view);
	Rwidget_set_event_callback(widget, rw_view_event, view);
	Rwidget_set_destroy_callback(widget, rw_view_destroyed, view);
	Rwidget_set_focusable(widget, R_TRUE);
	rw_view_repaint_later(view);
	rw_view_open(view);
	return widget;
}

int Rweb_view_is_valid(Rid widget) {
	return rw_view_of(widget) != NULL && Rwidget_is_valid(widget);
}

void Rweb_view_load_url(Rid widget, const char* url) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_load_url");
	rw_text_t params;
	if (!view) return;
	rw_view_drop_html(view);
	view->has_page = 1;
	memset(&params, 0, sizeof(params));
	rw_text_puts(&params, "{\"url\":");
	rw_text_json(&params, url && url[0] ? url : "about:blank");
	rw_text_puts(&params, "}");
	rw_view_send(view, "Page.navigate", params.data, RW_KIND_NONE, NULL, NULL);
	rw_text_free(&params);
}

void Rweb_view_load_file(Rid widget, const char* path) {
	char* url;
	if (!rw_view_checked(widget, "Rweb_view_load_file")) return;
	url = rw_file_url(path);
	if (url) Rweb_view_load_url(widget, url);
	rw_free(url);
}

void Rweb_view_load_html(Rid widget, const char* html, const char* base_url) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_load_html");
	rw_text_t page, script;
	if (!view) return;
	memset(&page, 0, sizeof(page));
	memset(&script, 0, sizeof(script));
	if (base_url && base_url[0]) {
		rw_text_puts(&page, "<base href=\"");
		rw_text_puts(&page, base_url);
		rw_text_puts(&page, "\">");
	}
	rw_text_puts(&page, html ? html : "");
	/* The bridge is set up here as well: recent Chromium does not run the scripts of
	   Page.addScriptToEvaluateOnNewDocument for an about:blank that replaces about:blank,
	   so the page written below would find no window.raven (issue #10). */
	rw_text_puts(&script, g_rw_bridge);
	rw_text_puts(&script, g_rw_cursor);
	rw_text_puts(&script, "(function(html){ document.open(); document.write(html); document.close(); })(");
	rw_text_json(&script, page.data ? page.data : "");
	rw_text_puts(&script, ")");
	rw_view_drop_html(view);
	view->page_reached = 1;
	if (!view->has_page) {
		/* the view still holds the empty page it was created with: the text is written into it */
		view->has_page = 1;
		rw_view_script(view, script.data, RW_KIND_NONE, NULL, NULL);
	} else {
		/*
		 * Another page is shown: an empty one first, then the text written into it as a
		 * page that loads would be (its scripts run). The text waits until the empty page
		 * has finished loading: written while it is still being committed, it crashes the
		 * page of recent Chromium ("The page stopped working.").
		 */
		view->html_write = script.data;
		script.data = NULL;
		rw_view_send(view, "Page.navigate", "{\"url\":\"about:blank\"}", RW_KIND_NONE, NULL, NULL);
	}
	rw_text_free(&page);
	rw_text_free(&script);
}

void Rweb_view_reload(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_reload");
	if (!view) return;
	rw_view_drop_html(view);
	rw_view_send(view, "Page.reload", NULL, RW_KIND_NONE, NULL, NULL);
}

void Rweb_view_stop(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_stop");
	if (view) rw_view_send(view, "Page.stopLoading", NULL, RW_KIND_NONE, NULL, NULL);
}

static void rw_view_history(rw_view_t* view, int entry) {
	char params[64];
	if (entry < 0) return;
	rw_view_drop_html(view);
	snprintf(params, sizeof(params), "{\"entryId\":%d}", entry);
	rw_view_send(view, "Page.navigateToHistoryEntry", params, RW_KIND_NONE, NULL, NULL);
}

void Rweb_view_go_back(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_go_back");
	if (view) rw_view_history(view, view->back_entry);
}

void Rweb_view_go_forward(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_go_forward");
	if (view) rw_view_history(view, view->forward_entry);
}

int Rweb_view_can_go_back(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_can_go_back");
	return view && view->back_entry >= 0;
}

int Rweb_view_can_go_forward(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_can_go_forward");
	return view && view->forward_entry >= 0;
}

const char* Rweb_view_get_url(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_get_url");
	return view && view->url ? view->url : "";
}

const char* Rweb_view_get_title(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_get_title");
	return view && view->title ? view->title : "";
}

int Rweb_view_is_loading(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_is_loading");
	return view && view->loading;
}

int Rweb_view_is_ready(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_is_ready");
	return view && view->state == RW_STATE_READY;
}

const char* Rweb_view_get_error(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_get_error");
	return view && view->state == RW_STATE_FAILED ? view->error : "";
}

Rid Rweb_view_get_texture(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_get_texture");
	/* (drawn by the application: looked at all the same) */
	if (view) rw_view_seen(view);
	return view && view->texture != R_INVALID_ID && Rtexture_is_valid(view->texture) ? view->texture : R_INVALID_ID;
}

uint8_t* Rweb_view_copy_picture(Rid widget, float x, float y, float width, float height, int* pixels_wide, int* pixels_high) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_copy_picture");
	float scale;
	int left, top, right, bottom, row;
	uint8_t* out;
	if (pixels_wide) *pixels_wide = 0;
	if (pixels_high) *pixels_high = 0;
	if (!view || !view->pixels) return NULL;
	scale = view->picture_scale > 0.0f ? view->picture_scale : 1.0f;
	left = (int)floorf(fmaxf(0.0f, x) * scale);
	top = (int)floorf(fmaxf(0.0f, y) * scale);
	right = (int)ceilf(fminf((x + width) * scale, (float)view->picture_width));
	bottom = (int)ceilf(fminf((y + height) * scale, (float)view->picture_height));
	if (right <= left || bottom <= top) return NULL;
	out = (uint8_t*)Rpixels_alloc((size_t)(right - left) * (size_t)(bottom - top) * 4);
	if (!out) return NULL;
	for (row = top; row < bottom; row++) {
		memcpy(out + (size_t)(row - top) * (size_t)(right - left) * 4,
			view->pixels + ((size_t)row * (size_t)view->picture_width + (size_t)left) * 4, (size_t)(right - left) * 4);
	}
	if (pixels_wide) *pixels_wide = right - left;
	if (pixels_high) *pixels_high = bottom - top;
	return out;
}

void Rweb_view_set_corner_radius(Rid widget, float radius) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_set_corner_radius");
	if (!view || !isfinite(radius)) return;
	radius = radius > 0.0f ? radius : 0.0f;
	if (radius == view->corner_radius) return;
	view->corner_radius = radius;
	Rwidget_invalidate(widget);
}

void Rweb_view_set_zoom(Rid widget, float zoom) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_set_zoom");
	if (!view) return;
	if (!(zoom > 0.0f)) zoom = 1.0f;
	if (zoom < 0.25f) zoom = 0.25f;
	if (zoom > 5.0f) zoom = 5.0f;
	view->zoom = zoom;
	/* (the next paint tells the browser) */
	Rwidget_invalidate(widget);
}

float Rweb_view_get_zoom(Rid widget) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_get_zoom");
	return view ? view->zoom : 1.0f;
}

void Rweb_view_set_frames(Rid widget, RWebFrames format, int quality) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_set_frames");
	if (!view) return;
	if (quality < 1) quality = 1;
	if (quality > 100) quality = 100;
	if (view->frames == format && view->quality == quality) return;
	view->frames = format == R_WEB_FRAMES_JPEG ? R_WEB_FRAMES_JPEG : R_WEB_FRAMES_PNG;
	view->quality = quality;
	if (view->state == RW_STATE_READY && !view->cast_paused) {
		rw_view_send(view, "Page.stopScreencast", NULL, RW_KIND_NONE, NULL, NULL);
		rw_view_cast(view);
	}
}

void Rweb_view_run_javascript(Rid widget, const char* script, RWebResultCallback callback, void* user_data) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_run_javascript");
	if (!view || !script) return;
	rw_view_script(view, script, callback ? RW_KIND_SCRIPT : RW_KIND_NONE, callback, user_data);
}

void Rweb_view_add_start_script(Rid widget, const char* script) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_add_start_script");
	rw_text_t params;
	if (!view || !script) return;
	memset(&params, 0, sizeof(params));
	rw_text_puts(&params, "{\"source\":");
	rw_text_json(&params, script);
	rw_text_puts(&params, "}");
	rw_view_send(view, "Page.addScriptToEvaluateOnNewDocument", params.data, RW_KIND_NONE, NULL, NULL);
	rw_text_free(&params);
}

void Rweb_view_set_message_callback(Rid widget, RWebMessageCallback callback, void* user_data) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_set_message_callback");
	if (!view) return;
	view->message_callback = callback;
	view->message_user = user_data;
}

void Rweb_view_set_input_callback(Rid widget, RWebInputCallback callback, void* user_data) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_set_input_callback");
	if (!view) return;
	view->input_callback = callback;
	view->input_user = user_data;
}

void Rweb_view_set_event_callback(Rid widget, RWebEventCallback callback, void* user_data) {
	rw_view_t* view = rw_view_checked(widget, "Rweb_view_set_event_callback");
	if (!view) return;
	view->event_callback = callback;
	view->event_user = user_data;
}

/* ---------------------------------------------------------------------------
 *  XML: <WebView Url="..." Source="page.html" Zoom="1.25" Frames="Jpeg" Quality="80">html</WebView>
 * ------------------------------------------------------------------------- */

static int rw_same(const char* a, const char* b) {
	for (; *a && *b; a++, b++) {
		char x = *a, y = *b;
		if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
		if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
		if (x != y) return 0;
	}
	return *a == *b;
}

static Rid rw_xml_create(const char* tag, void* user_data) {
	(void)tag;
	(void)user_data;
	return Rweb_view_create();
}

static int rw_xml_attribute(Rid widget, const char* name, const char* value, void* user_data) {
	rw_view_t* view = rw_view_of(widget);
	(void)user_data;
	if (!view) return R_FALSE;
	if (rw_same(name, "Url") || rw_same(name, "Src")) {
		Rweb_view_load_url(widget, value);
	} else if (rw_same(name, "Source") || rw_same(name, "File")) {
		/* a file next to the document that names it */
		Rweb_view_load_file(widget, Rxml_resolve_path(value));
	} else if (rw_same(name, "Html") || rw_same(name, "Text")) {
		Rweb_view_load_html(widget, value, NULL);
	} else if (rw_same(name, "Zoom")) {
		float zoom = (float)atof(value);
		if (!(zoom > 0.0f)) return R_FALSE;
		Rweb_view_set_zoom(widget, zoom);
	} else if (rw_same(name, "Frames")) {
		if (rw_same(value, "Jpeg") || rw_same(value, "Jpg")) Rweb_view_set_frames(widget, R_WEB_FRAMES_JPEG, view->quality);
		else if (rw_same(value, "Png")) Rweb_view_set_frames(widget, R_WEB_FRAMES_PNG, view->quality);
		else return R_FALSE;
	} else if (rw_same(name, "Quality")) {
		int quality = atoi(value);
		if (quality < 1 || quality > 100) return R_FALSE;
		Rweb_view_set_frames(widget, view->frames, quality);
	} else {
		return R_FALSE;
	}
	return R_TRUE;
}

void Rweb_register_xml(void) {
	Rxml_register_tag("WebView", rw_xml_create, rw_xml_attribute, NULL);
}
