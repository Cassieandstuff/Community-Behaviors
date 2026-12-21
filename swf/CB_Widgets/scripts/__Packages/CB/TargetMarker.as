/// @brief One target marker: a chevron whose tip sits at the clip's origin, pointing down at the actor under it.
///        White for a target CB blends between, yellow for the primary one. C++ (TargetMarkers.cpp) places it each
///        frame and calls setPrimary / leave / isReadyToRemove.
class CB.TargetMarker extends MovieClip
{
   static var COLOR_TARGET = 0xFFFFFF;
   static var COLOR_PRIMARY = 0xFFD21F;
   /// @brief Alpha points per frame for the fade in and out.
   static var FADE_STEP = 12;
   /// @brief Pixels between the top of the actor's TrueHUD info bar and the chevron's tip.
   static var BAR_GAP = 6;

   var bPrimary = false;
   var bLeaving = false;
   var bReadyToRemove = false;
   var onEnterFrame;

   function TargetMarker()
   {
      super();
      this._alpha = 0;
      this.draw();
      this.onEnterFrame = this.tick;
   }

   function setPrimary(a_bPrimary)
   {
      if(this.bPrimary == a_bPrimary)
      {
         return undefined;
      }
      this.bPrimary = a_bPrimary;
      this.draw();
   }

   /// @brief Starts the fade out; isReadyToRemove turns true once it is invisible.
   function leave(a_bLeaving)
   {
      this.bLeaving = a_bLeaving;
      if(!a_bLeaving)
      {
         this.bReadyToRemove = false;
      }
   }

   /// @brief Puts the tip at (a_x, a_y), the point C++ projected above the actor, or above the actor's floating info bar
   ///        when TrueHUD shows one, so the marker follows TrueHUD's own anchor, offset and scale settings.
   /// @param a_key the actor handle, as TrueHUD keys _root.TrueHUD.infoBarWidgets
   function place(a_x, a_y, a_key)
   {
      this._visible = true;
      this._x = a_x;
      this._y = a_y;
      var bar = _root.TrueHUD.infoBarWidgets[a_key];
      if(bar == undefined || !bar._visible || bar._alpha <= 0)
      {
         return undefined;
      }
      var bounds = bar.getBounds(this._parent);
      if(bounds.yMax > bounds.yMin && bounds.yMin - CB.TargetMarker.BAR_GAP < this._y)
      {
         this._y = bounds.yMin - CB.TargetMarker.BAR_GAP;
      }
   }

   function hide()
   {
      this._visible = false;
   }

   function isReadyToRemove()
   {
      return this.bReadyToRemove;
   }

   function tick()
   {
      if(this.bLeaving)
      {
         this._alpha = Math.max(0,this._alpha - CB.TargetMarker.FADE_STEP);
         if(this._alpha <= 0)
         {
            this.bReadyToRemove = true;
         }
      }
      else if(this._alpha < 100)
      {
         this._alpha = Math.min(100,this._alpha + CB.TargetMarker.FADE_STEP);
      }
   }

   /// @note A dark outline keeps the white chevron readable against snow and sky.
   function draw()
   {
      this.clear();
      this.lineStyle(2,0x000000,55);
      this.beginFill(!this.bPrimary ? CB.TargetMarker.COLOR_TARGET : CB.TargetMarker.COLOR_PRIMARY,100);
      this.moveTo(-11,-16);
      this.lineTo(0,-9);
      this.lineTo(11,-16);
      this.lineTo(0,0);
      this.lineTo(-11,-16);
      this.endFill();
   }
}
