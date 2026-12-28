// Cover carousel: downloads GameTDB full covers and draws them as 3D cases.
#pragma once
#define COVER_TITLE_Y 580 // the cases end above this, except while one opens
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
void carouselInit(int count);
void carouselClear(void); // forgets the games and their textures, for a new carouselInit
void carouselSetGame(int i, const char *id6, SDL_Texture *icon, int isWua);
void carouselDraw(SDL_Renderer *ren, int sel, float pos); // pos: the game at the middle of the screen, 2.5 is halfway from 2 to 3
void carouselStop(void); // stops downloading; drawing again restarts it
void carouselPlay(int sel); // case opens, disc lifts out and spins
int carouselPlaying(void);
int carouselDone(void);
void carouselSkip(void);
void carouselReset(void);
void carouselSetFont(TTF_Font *f); // used for the lettering on the stand-in disc
void carouselPrepare(SDL_Renderer *ren, int sel); // turn finished covers into textures, without drawing
int carouselReadyAround(int sel, int radius);
