/// @brief A button to press in time: its glyph at the clip's origin and a ring that shrinks onto it until time runs out.
/// @note  No clock here: every frame C++ (features/Prompt/Prompt.cpp) says how much time is left, or how long ago it ended,
///        and this draws that moment. So the ring can't disagree with the deadline, and a pause stops it.
/// @note  Everything is drawn; no pictures. Sizes are pixels at scale 100, angles radians, colors 0xRRGGBB.
class CB.Prompt extends MovieClip
{
   static var COLOR_BONE = 0xEFE9DA;
   static var COLOR_DARK = 0x15171A;
   static var COLOR_GOLD = 0xF0B24A;
   static var COLOR_RED = 0xE2503C;
   static var COLOR_EDGE = 0x0B0D0F;
   static var EDGE_ALPHA = 55;
   static var FAINT_ALPHA = 45;

   static var RING_START = 132;
   static var RING_END = 46;
   static var RING_WIDTH = 5;
   static var RING_WIDTH_LAST = 9;
   /// @brief How much wider the dark edge behind the ring is, so it reads on snow and sky.
   static var RING_EDGE = 5;
   /// @brief Shares of the time left below which the ring turns gold, then red and thicker.
   static var GOLD_BELOW = 0.6;
   static var RED_BELOW = 0.25;
   /// @brief The button's beat in the red: this much larger, at this many radians a second.
   static var BEAT = 0.07;
   static var BEAT_RATE = 16;

   /// @brief Pressed in time: the button dips, a gold ring bursts outward, then all of it fades.
   static var HIT_TIME = 0.35;
   static var HIT_REACH = 120;
   static var HIT_WIDTH = 10;
   static var HIT_DIP = 0.85;
   static var HIT_DIP_SHARE = 0.3;
   static var HIT_FADE_AT = 0.5;
   /// @brief Too late: the ring's four pieces move out and fade while the button sinks and dims, then the button goes too.
   static var MISS_TIME = 0.4;
   static var MISS_OUT = 18;
   static var MISS_SINK = 10;
   static var MISS_DIM = 0.25;
   static var MISS_HALF_ARC = 0.5;
   static var MISS_FIRST_ANGLE = 0.35;
   static var FADE_TIME = 0.25;

   static var FONT = "$EverywhereMediumFont";
   static var LINE = 3;
   static var SYMBOL_LINE = 4.5;
   static var KEY_HALF = 34;
   /// @brief Between a long key name and the keycap's sides.
   static var KEY_PAD = 14;

   var ring;
   var glyph;

   function Prompt()
   {
      super();
      this.ring = this.createEmptyMovieClip("ring",1);
      this.glyph = this.createEmptyMovieClip("glyph",2);
      this._visible = false;
   }

   function place(a_x, a_y, a_scale)
   {
      this._x = a_x;
      this._y = a_y;
      this._xscale = a_scale;
      this._yscale = a_scale;
      this._visible = true;
   }

   /// @brief One frame of the countdown.
   /// @param a_left    the share of the time left, 1 to 0
   /// @param a_elapsed seconds since it began, for the beat
   function showLeft(a_left, a_elapsed)
   {
      var left = Math.max(0,Math.min(1,a_left));
      var last = left < CB.Prompt.RED_BELOW;
      var radius = CB.Prompt.RING_END + (CB.Prompt.RING_START - CB.Prompt.RING_END) * left;
      var width = !last ? CB.Prompt.RING_WIDTH : CB.Prompt.RING_WIDTH_LAST;
      var color = CB.Prompt.COLOR_BONE;
      if(last)
      {
         color = CB.Prompt.COLOR_RED;
      }
      else if(left < CB.Prompt.GOLD_BELOW)
      {
         color = CB.Prompt.COLOR_GOLD;
      }
      this.ring.clear();
      this.ring.lineStyle(2,CB.Prompt.COLOR_BONE,CB.Prompt.FAINT_ALPHA);
      this.circle(this.ring,CB.Prompt.RING_END);
      this.ring.lineStyle(width + CB.Prompt.RING_EDGE,CB.Prompt.COLOR_EDGE,CB.Prompt.EDGE_ALPHA);
      this.circle(this.ring,radius);
      this.ring.lineStyle(width,color,100);
      this.circle(this.ring,radius);
      this.pose(!last ? 1 : 1 + CB.Prompt.BEAT * Math.abs(Math.sin(a_elapsed * CB.Prompt.BEAT_RATE)),0);
      this._alpha = 100;
   }

   /// @brief One frame of "pressed in time".
   /// @param a_since seconds since the press
   function showHit(a_since)
   {
      var k = Math.min(1,a_since / CB.Prompt.HIT_TIME);
      var rest = 1 - k;
      this.ring.clear();
      if(k < 1)
      {
         this.ring.lineStyle(CB.Prompt.HIT_WIDTH * rest + 0.5,CB.Prompt.COLOR_GOLD,100 * rest);
         this.circle(this.ring,CB.Prompt.RING_END + CB.Prompt.HIT_REACH * (1 - rest * rest * rest));
      }
      var back = Math.max(0,(k - CB.Prompt.HIT_DIP_SHARE) / (1 - CB.Prompt.HIT_DIP_SHARE));
      this.pose(CB.Prompt.HIT_DIP + (1 - CB.Prompt.HIT_DIP) * back,0);
      this._alpha = 100 * this.faded(a_since - CB.Prompt.HIT_FADE_AT);
   }

   /// @brief One frame of "too late".
   /// @param a_since seconds since the time ran out
   function showMiss(a_since)
   {
      var k = Math.min(1,a_since / CB.Prompt.MISS_TIME);
      this.ring.clear();
      if(k < 1)
      {
         this.ring.lineStyle(CB.Prompt.RING_WIDTH,CB.Prompt.COLOR_RED,100 * (1 - k));
         var i = 0;
         while(i < 4)
         {
            var angle = CB.Prompt.MISS_FIRST_ANGLE + i * Math.PI / 2;
            var out = CB.Prompt.MISS_OUT * k;
            this.arc(this.ring,Math.cos(angle) * out,Math.sin(angle) * out,CB.Prompt.RING_END,angle - CB.Prompt.MISS_HALF_ARC,angle + CB.Prompt.MISS_HALF_ARC,2);
            i++;
         }
      }
      this.pose(1,CB.Prompt.MISS_SINK * k);
      this._alpha = 100 * (1 - (1 - CB.Prompt.MISS_DIM) * k) * this.faded(a_since - CB.Prompt.MISS_TIME);
   }

   /// @brief One frame of leaving with no result: whoever asked for it stopped asking. It keeps its last picture.
   function showGone(a_since)
   {
      this._alpha = 100 * this.faded(a_since);
   }

   /// @brief Whether the ending just drawn has faded out.
   function isReadyToRemove()
   {
      return this._alpha <= 0;
   }

   /// @brief What to press.
   /// @param a_shape face, bumper, trigger, stick, pad, menu, view, cross, circle, square, triangle, or key
   /// @param a_label the letters on it; for pad, the arrow's turn in degrees
   function setButton(a_shape, a_label)
   {
      var g = this.glyph;
      g.clear();
      g.arrow.removeMovieClip();
      g.label.removeTextField();
      switch(a_shape)
      {
         case "bumper":
            this.body(g);
            this.roundRect(g,-38,-22,76,44,14);
            g.endFill();
            this.write(g,a_label,26,0);
            break;
         case "trigger":
            this.body(g);
            g.moveTo(-28,30);
            g.lineTo(-28,-6);
            g.curveTo(-28,-34,0,-34);
            g.curveTo(28,-34,28,-6);
            g.lineTo(28,30);
            g.curveTo(28,34,24,34);
            g.lineTo(-24,34);
            g.curveTo(-28,34,-28,30);
            g.endFill();
            this.write(g,a_label,26,3);
            break;
         case "stick":
            this.disc(g);
            g.lineStyle(2,CB.Prompt.COLOR_BONE,100);
            this.circle(g,25);
            this.write(g,a_label,22,0);
            break;
         case "pad":
            this.body(g);
            this.path(g,[-12,-34,12,-34,12,-12,34,-12,34,12,12,12,12,34,-12,34,-12,12,-34,12,-34,-12,-12,-12,-12,-34]);
            g.endFill();
            var arrow = g.createEmptyMovieClip("arrow",1);
            arrow.beginFill(CB.Prompt.COLOR_BONE,100);
            this.path(arrow,[-8,-13,0,-28,8,-13,-8,-13]);
            arrow.endFill();
            arrow._rotation = Number(a_label);
            break;
         case "menu":
            this.disc(g);
            this.symbol(g);
            this.path(g,[-14,-10,14,-10]);
            this.path(g,[-14,0,14,0]);
            this.path(g,[-14,10,14,10]);
            break;
         case "view":
            this.disc(g);
            this.symbol(g);
            this.path(g,[-15,-13,6,-13,6,3,-15,3,-15,-13]);
            this.path(g,[-5,9,-5,13,15,13,15,-4,12,-4]);
            break;
         case "cross":
            this.disc(g);
            this.symbol(g);
            this.path(g,[-13,-13,13,13]);
            this.path(g,[13,-13,-13,13]);
            break;
         case "circle":
            this.disc(g);
            this.symbol(g);
            this.circle(g,16);
            break;
         case "square":
            this.disc(g);
            this.symbol(g);
            this.path(g,[-14,-14,14,-14,14,14,-14,14,-14,-14]);
            break;
         case "triangle":
            this.disc(g);
            this.symbol(g);
            this.path(g,[0,-17,16,12,-16,12,0,-17]);
            break;
         case "key":
            var half = Math.max(CB.Prompt.KEY_HALF,this.write(g,a_label,a_label.length > 1 ? 24 : 32,-5) / 2 + CB.Prompt.KEY_PAD);
            this.body(g);
            this.roundRect(g,- half,- CB.Prompt.KEY_HALF,half * 2,CB.Prompt.KEY_HALF * 2,9);
            g.endFill();
            g.lineStyle(2,CB.Prompt.COLOR_BONE,CB.Prompt.FAINT_ALPHA);
            this.roundRect(g,8 - half,-30,half * 2 - 16,50,6);
            break;
         default:
            this.disc(g);
            this.write(g,a_label,36,0);
      }
   }

   function pose(a_scale, a_down)
   {
      this.glyph._xscale = 100 * a_scale;
      this.glyph._yscale = 100 * a_scale;
      this.glyph._y = a_down;
   }

   /// @return 1 until a_since passes 0, then down to 0 over FADE_TIME
   function faded(a_since)
   {
      return Math.max(0,Math.min(1,1 - a_since / CB.Prompt.FADE_TIME));
   }

   /// @brief Letters centered on the glyph, a_y down from its middle.
   /// @return their width
   function write(a_clip, a_text, a_size, a_y)
   {
      a_clip.createTextField("label",2,0,0,10,10);
      var field = a_clip.label;
      var format = new TextFormat();
      format.font = CB.Prompt.FONT;
      format.size = a_size;
      format.color = CB.Prompt.COLOR_BONE;
      field.embedFonts = false;
      field.selectable = false;
      field.autoSize = "left";
      field.setNewTextFormat(format);
      field.text = a_text;
      field.setTextFormat(format);
      field._x = (- field._width) / 2;
      field._y = a_y - field._height / 2;
      return field._width;
   }

   function body(a_clip)
   {
      a_clip.lineStyle(CB.Prompt.LINE,CB.Prompt.COLOR_BONE,100);
      a_clip.beginFill(CB.Prompt.COLOR_DARK,100);
   }

   function symbol(a_clip)
   {
      a_clip.lineStyle(CB.Prompt.SYMBOL_LINE,CB.Prompt.COLOR_BONE,100);
   }

   function disc(a_clip)
   {
      this.body(a_clip);
      this.circle(a_clip,34);
      a_clip.endFill();
   }

   /// @param a_points x, y, x, y, ...
   function path(a_clip, a_points)
   {
      a_clip.moveTo(a_points[0],a_points[1]);
      var i = 2;
      while(i < a_points.length)
      {
         a_clip.lineTo(a_points[i],a_points[i + 1]);
         i += 2;
      }
   }

   function circle(a_clip, a_radius)
   {
      this.arc(a_clip,0,0,a_radius,0,Math.PI * 2,8);
   }

   /// @brief An arc from a_from to a_to, as a_steps quadratic curves.
   function arc(a_clip, a_x, a_y, a_radius, a_from, a_to, a_steps)
   {
      var step = (a_to - a_from) / a_steps;
      var reach = a_radius / Math.cos(step / 2);
      a_clip.moveTo(a_x + Math.cos(a_from) * a_radius,a_y + Math.sin(a_from) * a_radius);
      var i = 1;
      while(i <= a_steps)
      {
         var end = a_from + step * i;
         var mid = end - step / 2;
         a_clip.curveTo(a_x + Math.cos(mid) * reach,a_y + Math.sin(mid) * reach,a_x + Math.cos(end) * a_radius,a_y + Math.sin(end) * a_radius);
         i++;
      }
   }

   function roundRect(a_clip, a_x, a_y, a_w, a_h, a_r)
   {
      var right = a_x + a_w;
      var bottom = a_y + a_h;
      a_clip.moveTo(a_x + a_r,a_y);
      a_clip.lineTo(right - a_r,a_y);
      a_clip.curveTo(right,a_y,right,a_y + a_r);
      a_clip.lineTo(right,bottom - a_r);
      a_clip.curveTo(right,bottom,right - a_r,bottom);
      a_clip.lineTo(a_x + a_r,bottom);
      a_clip.curveTo(a_x,bottom,a_x,bottom - a_r);
      a_clip.lineTo(a_x,a_y + a_r);
      a_clip.curveTo(a_x,a_y,a_x + a_r,a_y);
   }
}
