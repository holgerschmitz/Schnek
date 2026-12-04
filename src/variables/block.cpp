/*
 * block.cpp
 *
 * Created on: 2 May 2012
 * Author: Holger Schmitz
 * Email: holger@notjustphysics.com
 *
 * Copyright 2012 Holger Schmitz
 *
 * This file is part of Schnek.
 *
 * Schnek is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Schnek is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Schnek.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include "block.hpp"

#include "blockdata.hpp"

using namespace schnek;

BlockTree::BlockTree() : root(), cursor(), depth() {}

void BlockTree::addChild(pBlock child) {
  if (cursor) {
    cursor->addChild(child);
    child->setParent(cursor);
  }
  cursor = child;
  if (!root) root = child;
  depth.push(0);
}

void BlockTree::moveDown() {
  if (depth.size() > 0) ++(depth.top());
}

void BlockTree::moveUp() {
  if (depth.size() == 0) return;
  if (0 == depth.top()) {
    cursor = cursor->getParent();
    depth.pop();
  } else {
    --(depth.top());
  }
}

void Block::evaluateParameters() {
  blockParameters.evaluate();
  for (pBlock child : children) {
    child->evaluateParameters();
  }
}

void Block::setup() {
  this->initParameters(blockParameters);
  for (pBlock child : children) {
    child->setup();
  }
}

void Block::addChild(pBlock child) {
  children.push_back(child);
}

void Block::registerHierarchy() {
  this->registerData();
  for (pBlock child : children) {
    child->registerHierarchy();
  }
}

void Block::preInitHierarchy() {
  this->preInit();
  for (pBlock child : children) {
    child->preInitHierarchy();
  }
}

void Block::initHierarchy() {
  this->init();
  for (pBlock child : children) {
    child->initHierarchy();
  }
}

void Block::postInitHierarchy() {
  this->postInit();
  for (pBlock child : children) {
    child->postInitHierarchy();
  }
}

void Block::initAll() {
  Block *b = this;
  while (b->parent) b = &(*parent);

  b->evaluateParameters();
  b->registerHierarchy();
  b->preInitHierarchy();
  b->initHierarchy();
  b->postInitHierarchy();
}
