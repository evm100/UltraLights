"""homes without a time zone get America/Los_Angeles (the deployment's zone)

Programs, feed times and schedules run by the home's local clock. Homes made before there was
a default had none; new ones start with UL_DEFAULT_TIMEZONE.

Revision ID: b8e4f0a2c673
Revises: a7d3e9c1b562
Create Date: 2026-12-17 13:00:00
"""
from collections.abc import Sequence

from alembic import op

revision: str = "b8e4f0a2c673"
down_revision: str | None = "a7d3e9c1b562"
branch_labels: str | Sequence[str] | None = None
depends_on: str | Sequence[str] | None = None


def upgrade() -> None:
    op.execute("UPDATE homes SET timezone = 'America/Los_Angeles' WHERE timezone IS NULL")


def downgrade() -> None:
    pass  # which homes had none isn't recorded; leaving the zone set is harmless
