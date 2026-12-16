/**
 * Raven - widgets/scroll_box.c
 * ScrollBox (Slate SScrollBox): children stacked along one axis inside a
 * clipped, scrollable area.
 *
 * Scrolling only moves the children: their own layout is untouched, so the
 * cost of a scroll step does not depend on what the children contain.
 *
 * Keyboard scrolling (Rscroll_box_set_keyboard_scroll, XML KeyboardScroll="true"):
 * the box takes the focus (a stop of the Tab key) and scrolls with the arrows,
 * Page Up / Page Down, Home / End and Space / Shift+Space, while its content
 * is larger than it. For content that is only read; off by default, a box of
 * controls is walked by its controls.
 */

#include "common.h"

#define RVN_SCROLL_WHEEL_STEP 48.0f

typedef struct rvn_scroll_box_t {
	rvn_widget_t base;
	float spacing;
	ROrientation orientation;
	int scroll_both;
	/** R_TRUE: takes the focus and scrolls with the keys. */
	int keyboard;
	/** Along the stacking direction / across it. */
	rvn_scrollbar_t main_bar;
	rvn_scrollbar_t cross_bar;
} rvn_scroll_box_t;

static void rvn_scroll_box_init(rvn_widget_t* widget) {
	((rvn_scroll_box_t*)widget)->orientation = R_VERTICAL;
}

static int rvn_scroll_box_vertical(const rvn_widget_t* widget) {
	return ((const rvn_scroll_box_t*)widget)->orientation == R_VERTICAL;
}

/* Size of the stacked children: x = along the axis, y = across. */
static rvn_vec2_t rvn_scroll_box_content(rvn_widget_t* widget) {
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	int vertical = rvn_scroll_box_vertical(widget);
	float main = 0.0f, cross = 0.0f;
	uint32_t i, visible = 0;
	for (i = 0; i < widget->child_count; i++) {
		rvn_widget_t* child = widget->children[i];
		rvn_vec2_t size;
		if (rvn_widget_collapsed(child)) continue;
		size = rvn_widget_measure_slot(child);
		main += vertical ? size.y : size.x;
		cross = rvn_maxf(cross, vertical ? size.x : size.y);
		visible++;
	}
	if (visible > 1) main += box->spacing * (float)(visible - 1);
	return rvn_vec2(main, cross);
}

static rvn_vec2_t rvn_scroll_box_measure(rvn_widget_t* widget) {
	/* asks for the whole content; it scrolls when the parent gives less */
	rvn_vec2_t content = rvn_scroll_box_content(widget);
	return rvn_scroll_box_vertical(widget) ? rvn_vec2(content.y, content.x) : rvn_vec2(content.x, content.y);
}

static void rvn_scroll_box_arrange(rvn_widget_t* widget) {
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	int vertical = rvn_scroll_box_vertical(widget);
	float bar_size = rvn_widget_metric(widget, R_METRIC_SCROLLBAR_SIZE);
	float view_main = vertical ? widget->rect.h : widget->rect.w;
	float view_cross = vertical ? widget->rect.w : widget->rect.h;
	rvn_vec2_t content = rvn_scroll_box_content(widget);
	float cross_size, position;
	uint32_t i;

	/* a visible scrollbar takes its thickness from the other axis; an overlay one takes nothing */
	if (g_rvn.overlay_scrollbars) bar_size = 0.0f;
	if (content.x > view_main + 0.5f) view_cross -= bar_size;
	if (box->scroll_both && content.y > view_cross + 0.5f) {
		view_main -= bar_size;
		if (content.x > view_main + 0.5f && view_cross == (vertical ? widget->rect.w : widget->rect.h)) view_cross -= bar_size;
	}
	view_main = rvn_maxf(view_main, 0.0f);
	view_cross = rvn_maxf(view_cross, 0.0f);

	box->main_bar.content = content.x;
	box->main_bar.viewport = view_main;
	{
		float before = box->main_bar.offset;
		rvn_scrollbar_clamp(&box->main_bar);
		/* the content got shorter under a view at its end, and the offset came
		 * back with it: what is drawn comes back at once too. The smooth scroll
		 * would draw past the end of the content (a blank band) for a few frames. */
		if (box->main_bar.offset < before && box->main_bar.shown.started && box->main_bar.shown.value > box->main_bar.offset) {
			rvn_spring_set(&box->main_bar.shown, box->main_bar.offset);
		}
	}
	/* without cross scrolling the children are simply as wide as the view */
	cross_size = box->scroll_both ? rvn_maxf(content.y, view_cross) : view_cross;
	box->cross_bar.content = cross_size;
	box->cross_bar.viewport = view_cross;
	rvn_scrollbar_clamp(&box->cross_bar);

	position = -box->main_bar.offset;
	for (i = 0; i < widget->child_count; i++) {
		rvn_widget_t* child = widget->children[i];
		rvn_vec2_t size;
		float length;
		if (rvn_widget_collapsed(child)) continue;
		size = rvn_widget_measure_slot(child);
		length = vertical ? size.y : size.x;
		if (vertical) rvn_widget_arrange_slot(child, rvn_rect(-box->cross_bar.offset, position, cross_size, length));
		else rvn_widget_arrange_slot(child, rvn_rect(position, -box->cross_bar.offset, length, cross_size));
		position += length + box->spacing;
	}
}

/* Applies new scroll offsets at once: only the positions of the children change. */
static void rvn_scroll_box_apply(rvn_widget_t* widget) {
	rvn_scroll_box_arrange(widget);
	rvn_widget_invalidate_paint(widget);
}

static void rvn_scroll_box_tracks(const rvn_widget_t* widget, rvn_rect_t* main_track, rvn_rect_t* cross_track) {
	const rvn_scroll_box_t* box = (const rvn_scroll_box_t*)widget;
	float bar_size = rvn_widget_metric(widget, R_METRIC_SCROLLBAR_SIZE);
	int cross_needed = rvn_scrollbar_needed(&box->cross_bar);
	int main_needed = rvn_scrollbar_needed(&box->main_bar);
	if (rvn_scroll_box_vertical(widget)) {
		*main_track = rvn_rect(widget->rect.w - bar_size, 0.0f, bar_size, widget->rect.h - (cross_needed ? bar_size : 0.0f));
		*cross_track = rvn_rect(0.0f, widget->rect.h - bar_size, widget->rect.w - (main_needed ? bar_size : 0.0f), bar_size);
	} else {
		*main_track = rvn_rect(0.0f, widget->rect.h - bar_size, widget->rect.w - (cross_needed ? bar_size : 0.0f), bar_size);
		*cross_track = rvn_rect(widget->rect.w - bar_size, 0.0f, bar_size, widget->rect.h - (main_needed ? bar_size : 0.0f));
	}
}

/* Nothing of its own to draw: only moves the children from where the layout
 * put them (the offset) to where the scrolling is drawn this frame. */
static void rvn_scroll_box_paint(rvn_widget_t* widget, RPainter* painter) {
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	float main = box->main_bar.offset - rvn_scrollbar_shown(&box->main_bar, painter);
	float cross = box->cross_bar.offset - rvn_scrollbar_shown(&box->cross_bar, painter);
	/* whole pixels: scrolled text stays sharp */
	main = floorf(main * painter->scale + 0.5f) / painter->scale;
	cross = floorf(cross * painter->scale + 0.5f) / painter->scale;
	if (rvn_scroll_box_vertical(widget)) widget->child_shift = rvn_vec2(cross, main);
	else widget->child_shift = rvn_vec2(main, cross);
}

static void rvn_scroll_box_paint_overlay(rvn_widget_t* widget, RPainter* painter) {
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	rvn_rect_t main_track, cross_track;
	rvn_vec2_t origin = rvn_widget_origin(widget);
	float mouse_x = widget->window ? widget->window->mouse_x - origin.x : -1.0f;
	float mouse_y = widget->window ? widget->window->mouse_y - origin.y : -1.0f;
	int vertical = rvn_scroll_box_vertical(widget);

	rvn_scroll_box_tracks(widget, &main_track, &cross_track);
	rvn_scrollbar_paint(&box->main_bar, widget, painter, main_track, vertical, mouse_x, mouse_y);
	rvn_scrollbar_paint(&box->cross_bar, widget, painter, cross_track, !vertical, mouse_x, mouse_y);
	/* (inside: what is outside of the box is cut) */
	if (box->keyboard) rvn_paint_focus_inside(widget, painter, rvn_rect(0.0f, 0.0f, widget->rect.w, widget->rect.h),
		rvn_widget_metric(widget, R_METRIC_CORNER_RADIUS));
}

/* The keys of a box that scrolls with the keyboard. R_FALSE: not one of them. */
static int rvn_scroll_box_key(rvn_widget_t* widget, const REvent* event) {
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	int vertical = rvn_scroll_box_vertical(widget);
	rvn_scrollbar_t* bar = &box->main_bar;
	float page = rvn_maxf(RVN_SCROLL_WHEEL_STEP, box->main_bar.viewport - RVN_SCROLL_WHEEL_STEP);
	float delta = 0.0f;
	int changed;

	if (event->modifiers & (R_MOD_CTRL | R_MOD_ALT | R_MOD_SUPER)) return R_FALSE;
	switch ((int)event->key) {
		case R_KEY_UP:
		case R_KEY_DOWN:
			if (!vertical) bar = &box->cross_bar;
			delta = event->key == R_KEY_UP ? -RVN_SCROLL_WHEEL_STEP : RVN_SCROLL_WHEEL_STEP;
			break;
		case R_KEY_LEFT:
		case R_KEY_RIGHT:
			if (vertical) bar = &box->cross_bar;
			delta = event->key == R_KEY_LEFT ? -RVN_SCROLL_WHEEL_STEP : RVN_SCROLL_WHEEL_STEP;
			break;
		case R_KEY_PAGE_UP: delta = -page; break;
		case R_KEY_PAGE_DOWN: delta = page; break;
		case R_KEY_SPACE: delta = (event->modifiers & R_MOD_SHIFT) ? -page : page; break;
		case R_KEY_HOME: delta = -bar->offset; break;
		case R_KEY_END: delta = rvn_scrollbar_max(bar) - bar->offset; break;
		default: return R_FALSE;
	}
	/* nothing to scroll that way: the key is left to the others */
	if (!rvn_scrollbar_needed(bar)) return R_FALSE;
	/* (as the wheel: the content glides, and bounces at an end) */
	changed = delta != 0.0f && rvn_scrollbar_wheel(bar, delta);
	if (changed) rvn_scroll_box_apply(widget);
	else rvn_widget_invalidate_paint(widget);
	return R_TRUE;
}

static int rvn_scroll_box_event(rvn_widget_t* widget, const REvent* event) {
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	rvn_rect_t main_track, cross_track;
	int vertical = rvn_scroll_box_vertical(widget);
	int changed = R_FALSE, used;

	switch (event->type) {
		case R_EVENT_MOUSE_WHEEL: {
			/* the wheel scrolls vertically; with Shift, or on a horizontal box, horizontally */
			float along = vertical ? event->wheel_y : (event->wheel_y != 0.0f ? event->wheel_y : event->wheel_x);
			float across = vertical ? event->wheel_x : 0.0f;
			if (event->modifiers & R_MOD_SHIFT) {
				across = along;
				along = 0.0f;
			}
			if (along != 0.0f) changed |= rvn_scrollbar_wheel(&box->main_bar, -along * RVN_SCROLL_WHEEL_STEP);
			if (across != 0.0f) changed |= rvn_scrollbar_wheel(&box->cross_bar, -across * RVN_SCROLL_WHEEL_STEP);
			if (changed) rvn_scroll_box_apply(widget);
			else rvn_widget_invalidate_paint(widget);
			/* at the end of its range, the wheel goes to the scroll box above */
			return changed;
		}
		case R_EVENT_MOUSE_DOWN:
		case R_EVENT_MOUSE_MOVE:
		case R_EVENT_MOUSE_UP:
			rvn_scroll_box_tracks(widget, &main_track, &cross_track);
			used = rvn_scrollbar_event(&box->main_bar, widget, event, main_track, vertical, &changed);
			if (!used) used = rvn_scrollbar_event(&box->cross_bar, widget, event, cross_track, !vertical, &changed);
			if (changed) rvn_scroll_box_apply(widget);
			else if (used || event->type == R_EVENT_MOUSE_MOVE) rvn_widget_invalidate_paint(widget);
			return used;
		case R_EVENT_KEY_DOWN:
			/* (not the keys that come up from a control inside the box) */
			if (!box->keyboard || !(widget->flags & RVN_WF_FOCUSED) || event->target != widget->id) return R_FALSE;
			return rvn_scroll_box_key(widget, event);
		case R_EVENT_FOCUS_GAINED:
		case R_EVENT_FOCUS_LOST:
			rvn_widget_invalidate_paint(widget);
			return R_FALSE;
		default:
			return R_FALSE;
	}
}

/* A box that scrolls with the keyboard is a stop of the Tab key while there is something to scroll. */
static int rvn_scroll_box_tab_stop(rvn_widget_t* widget) {
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	if (!box->keyboard) return R_TRUE;
	if (widget->window && widget->window->needs_layout) rvn_window_layout(widget->window);
	return rvn_scrollbar_needed(&box->main_bar) || rvn_scrollbar_needed(&box->cross_bar);
}

static void rvn_scroll_box_set_keyboard(rvn_widget_t* widget, int enabled) {
	((rvn_scroll_box_t*)widget)->keyboard = enabled != 0;
	if (enabled) {
		widget->flags |= RVN_WF_FOCUSABLE;
	} else {
		widget->flags &= ~RVN_WF_FOCUSABLE;
		if (widget->window && widget->window->focus == widget) rvn_window_set_focus(widget->window, NULL);
	}
	rvn_widget_invalidate_paint(widget);
}

static int rvn_scroll_box_set_attribute(rvn_widget_t* widget, const char* name, const char* value) {
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	if (RVN_ATTR("Orientation")) {
		if (!rvn_parse_orientation(value, &box->orientation)) return R_FALSE;
	} else if (RVN_ATTR("ScrollBoth")) {
		if (!rvn_parse_bool(value, &box->scroll_both)) return R_FALSE;
	} else if (RVN_ATTR("Spacing")) {
		if (!rvn_parse_float(value, &box->spacing)) return R_FALSE;
	} else if (RVN_ATTR("KeyboardScroll")) {
		int flag;
		if (!rvn_parse_bool(value, &flag)) return R_FALSE;
		rvn_scroll_box_set_keyboard(widget, flag);
		return R_TRUE;
	} else {
		return R_FALSE;
	}
	rvn_widget_invalidate_layout(widget);
	return R_TRUE;
}

/* A finger drags the content; on the scrollbars, it drags the thumb. */
static int rvn_scroll_box_pan(rvn_widget_t* widget, float dx, float dy, int coasting) {
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	int vertical = rvn_scroll_box_vertical(widget);
	int moved = rvn_scrollbar_pan(&box->main_bar, -(vertical ? dy : dx), coasting);
	moved |= rvn_scrollbar_pan(&box->cross_bar, -(vertical ? dx : dy), coasting);
	if (moved) rvn_scroll_box_apply(widget);
	return moved;
}

static int rvn_scroll_box_touch_drags(rvn_widget_t* widget, float x, float y) {
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	rvn_rect_t main_track, cross_track;
	rvn_scroll_box_tracks(widget, &main_track, &cross_track);
	return (rvn_scrollbar_needed(&box->main_bar) && rvn_rect_contains(main_track, x, y)) ||
		(rvn_scrollbar_needed(&box->cross_bar) && rvn_rect_contains(cross_track, x, y));
}

const rvn_widget_class_t rvn_class_scroll_box = {
	.type = R_WIDGET_SCROLL_BOX,
	.name = "ScrollBox",
	.size = sizeof(rvn_scroll_box_t),
	.flags = RVN_CF_CLIP | RVN_CF_NO_MIRROR,
	.init = rvn_scroll_box_init,
	.measure = rvn_scroll_box_measure,
	.arrange = rvn_scroll_box_arrange,
	.paint = rvn_scroll_box_paint,
	.paint_overlay = rvn_scroll_box_paint_overlay,
	.event = rvn_scroll_box_event,
	.set_attribute = rvn_scroll_box_set_attribute,
	.tab_stop = rvn_scroll_box_tab_stop,
	.pan = rvn_scroll_box_pan,
	.touch_drags = rvn_scroll_box_touch_drags
};

/* ---------------------------------------------------------------------------
 *  Public API
 * ------------------------------------------------------------------------- */

/* Offsets are validated against the current layout. */
static void rvn_scroll_box_sync(rvn_widget_t* widget) {
	if (widget->window && widget->window->needs_layout) rvn_window_layout(widget->window);
}

void Rscroll_box_set_orientation(Rid id, ROrientation orientation) {
	RVN_WIDGET_VOID(widget, id, R_WIDGET_SCROLL_BOX);
	if (orientation != R_HORIZONTAL && orientation != R_VERTICAL) {
		rvn_error(R_ERROR_INVALID_ENUM, R_SEVERITY_ERROR, "Rscroll_box_set_orientation: invalid orientation");
		return;
	}
	((rvn_scroll_box_t*)widget)->orientation = orientation;
	rvn_widget_invalidate_layout(widget);
}

void Rscroll_box_set_scroll_both(Rid id, int enabled) {
	RVN_WIDGET_VOID(widget, id, R_WIDGET_SCROLL_BOX);
	((rvn_scroll_box_t*)widget)->scroll_both = enabled != 0;
	rvn_widget_invalidate_layout(widget);
}

void Rscroll_box_set_keyboard_scroll(Rid id, int enabled) {
	RVN_WIDGET_VOID(widget, id, R_WIDGET_SCROLL_BOX);
	rvn_scroll_box_set_keyboard(widget, enabled);
}

int Rscroll_box_get_keyboard_scroll(Rid id) {
	RVN_WIDGET(widget, id, R_WIDGET_SCROLL_BOX, R_FALSE);
	return ((rvn_scroll_box_t*)widget)->keyboard;
}

void Rscroll_box_set_offset(Rid id, float x, float y) {
	RVN_WIDGET_VOID(widget, id, R_WIDGET_SCROLL_BOX);
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	int vertical = rvn_scroll_box_vertical(widget);
	rvn_scroll_box_sync(widget);
	rvn_scrollbar_set(&box->main_bar, vertical ? y : x);
	rvn_scrollbar_set(&box->cross_bar, vertical ? x : y);
	rvn_scroll_box_apply(widget);
}

void Rscroll_box_get_offset(Rid id, float* x, float* y) {
	rvn_widget_t* widget;
	rvn_scroll_box_t* box;
	int vertical;
	if (x) *x = 0.0f;
	if (y) *y = 0.0f;
	widget = rvn_widget_check(id, R_WIDGET_SCROLL_BOX, __func__);
	if (!widget) return;
	box = (rvn_scroll_box_t*)widget;
	vertical = rvn_scroll_box_vertical(widget);
	if (x) *x = vertical ? box->cross_bar.offset : box->main_bar.offset;
	if (y) *y = vertical ? box->main_bar.offset : box->cross_bar.offset;
}

void Rscroll_box_scroll_to_end(Rid id) {
	RVN_WIDGET_VOID(widget, id, R_WIDGET_SCROLL_BOX);
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	rvn_scroll_box_sync(widget);
	rvn_scrollbar_set(&box->main_bar, rvn_scrollbar_max(&box->main_bar));
	rvn_scroll_box_apply(widget);
}

void Rscroll_box_skip_motion(Rid id) {
	RVN_WIDGET_VOID(widget, id, R_WIDGET_SCROLL_BOX);
	rvn_scroll_box_t* box = (rvn_scroll_box_t*)widget;
	rvn_scroll_box_sync(widget);
	rvn_spring_set(&box->main_bar.shown, box->main_bar.offset);
	rvn_spring_set(&box->cross_bar.shown, box->cross_bar.offset);
	rvn_widget_invalidate_paint(widget);
}

/* Moves a scroll bar so that a span of `size`, `position` away from the start of the view, is shown. */
static void rvn_scroll_box_reveal(rvn_scrollbar_t* bar, float position, float size) {
	float start = position + bar->offset;
	float end = start + size;
	/* (it fills the view already: a page that takes the focus stays where it was being read) */
	if (start <= bar->offset && end >= bar->offset + bar->viewport) return;
	if (start < bar->offset) rvn_scrollbar_set(bar, start);
	else if (end > bar->offset + bar->viewport) rvn_scrollbar_set(bar, end - bar->viewport);
}

void rvn_widget_reveal(rvn_widget_t* widget, float margin) {
	rvn_widget_t* ancestor;
	rvn_widget_t* target;
	rvn_scroll_box_sync(widget);
	target = widget;
	/* every scroll box above the widget brings it into its own view */
	for (ancestor = widget->parent; ancestor; ancestor = ancestor->parent) {
		rvn_scroll_box_t* box;
		rvn_vec2_t inner, outer;
		int vertical;
		if (ancestor->cls->type != R_WIDGET_SCROLL_BOX) continue;
		box = (rvn_scroll_box_t*)ancestor;
		vertical = rvn_scroll_box_vertical(ancestor);
		inner = rvn_widget_origin(target);
		outer = rvn_widget_origin(ancestor);
		/* (the margin only around the widget itself: a scroll box inside another one is shown as it is) */
		if (vertical) {
			rvn_scroll_box_reveal(&box->main_bar, inner.y - outer.y - margin, target->rect.h + margin * 2.0f);
			if (box->scroll_both) rvn_scroll_box_reveal(&box->cross_bar, inner.x - outer.x - margin, target->rect.w + margin * 2.0f);
		} else {
			rvn_scroll_box_reveal(&box->main_bar, inner.x - outer.x - margin, target->rect.w + margin * 2.0f);
			if (box->scroll_both) rvn_scroll_box_reveal(&box->cross_bar, inner.y - outer.y - margin, target->rect.h + margin * 2.0f);
		}
		rvn_scroll_box_apply(ancestor);
		target = ancestor;
		margin = 0.0f;
	}
}

void Rwidget_scroll_into_view(Rid id) {
	RVN_WIDGET_VOID(widget, id, 0);
	rvn_widget_reveal(widget, 0.0f);
}
